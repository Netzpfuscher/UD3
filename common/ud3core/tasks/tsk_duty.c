/**
 * @file tsk_duty.c
 * @brief Duty cycle measurement task implementation
 *
 * Monitors interrupter on-time using a hardware counter (OnTimeCounter).
 * Calculates duty cycle percentage with 0.1% resolution every 100ms.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>

/* RTOS includes. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

#include "cli_common.h"
#include "tsk_cli.h"
#include "telemetry.h"
#include "helper/teslaterm.h"
#include "tsk_priority.h"
#include "grid_limit.h"
#include "interrupter.h"
#include "qcw.h"
#include "tasks/tsk_analog.h"
#include "alarmevent.h"
#include "ZCDtoPWM.h"
#include "tasks/tsk_fault.h"
#include <math.h>

#define TSK_DUTY_PERIOD_MS  100   //ms

/* ------------------------------------------------------------------------ */
/* Grid / fuse current limiter                                             */
/* ------------------------------------------------------------------------ */

#define GRID_SCALE_MAX 1000u
#define GRID_DT_S       ((float)TSK_DUTY_PERIOD_MS / 1000.0f)

/*
 * Breaker models, as multiples x of the rated current In:
 * - x_hold: highest current the breaker carries indefinitely (IEC 60898: conventional non-tripping current
 *   1.13 In; UL 489: 100 %). Below it the thermal model never trips.
 * - x_ref, t_ref: one point of the thermal curve the model is fitted to, on the fast side of the tolerance band
 *   (IEC 60898: 2.55 In trips after 1..60 s for In <= 32 A, the model 5 s; UL 489: 200 % within 2 min, the model
 *   10 s). The thermal time constant follows from it: tau = t_ref / ln(x_ref^2 / (x_ref^2 - x_hold^2)).
 * - x_mag: lower end of the instant (magnetic) trip band: A 2..3, B 3..5, C 5..10, D 10..20 In; UL 489 breakers
 *   have no classes, typical residential ones start at about 5 In.
 */
typedef struct {
    const char *name;
    float x_hold;
    float x_ref;
    float t_ref;
    float x_mag;
} grid_breaker_t;

static const grid_breaker_t grid_breakers[] = {
    [GRID_BREAKER_A]  = {"A",           1.13f, 2.55f, 5.0f,  2.0f},
    [GRID_BREAKER_B]  = {"B",           1.13f, 2.55f, 5.0f,  3.0f},
    [GRID_BREAKER_C]  = {"C",           1.13f, 2.55f, 5.0f,  5.0f},
    [GRID_BREAKER_D]  = {"D",           1.13f, 2.55f, 5.0f, 10.0f},
    [GRID_BREAKER_US] = {"US (UL 489)", 1.00f, 2.00f, 10.0f, 5.0f},
};

/*
 * The 100 ms average of the line current is far below its peaks (a capacitor-input rectifier draws narrow
 * pulses), and the magnetic trip reacts to the peaks. So the instant level is taken this far below x_mag.
 */
#define GRID_INSTANT_FRACTION 0.6f
//Instant level exceeded this long, although the output is being cut: trip
#define GRID_INSTANT_TRIP_MS  500u
//The breaker cools slower than it heats up: on the safe side for repeated bursts
#define GRID_COOL_SLOWER      4.0f

static const char * const grid_supplies[] = {
    [GRID_SUPPLY_SINGLE]  = "single phase",
    [GRID_SUPPLY_DOUBLER] = "single phase, voltage doubler",
    [GRID_SUPPLY_THREE]   = "three phase",
};

/*
 * RMS line current per phase for each ampere of average rectified current, if the line current were a sine:
 * - single phase bridge: the rectified current is |i_line|, so its average is the line current's rectified
 *   mean; RMS = pi / (2 sqrt 2) = 1.111 times that.
 * - voltage doubler: each capacitor is charged in one half wave and both carry the bus current, so the line
 *   delivers twice the bus current's charge: 2 x 1.111.
 * - three phase bridge: P = sqrt3 V_LL I_L = V_dc I_dc with V_dc = 3 sqrt2 / pi V_LL: I_L = sqrt6 / pi = 0.780.
 * The form factor (grid_form) says how much more RMS the real, pulsed line current has than that sine.
 */
static const float grid_supply_factor[] = {
    [GRID_SUPPLY_SINGLE]  = 1.1107f,
    [GRID_SUPPLY_DOUBLER] = 2.2214f,
    [GRID_SUPPLY_THREE]   = 0.7797f,
};
//Typical form factors of capacitor-input rectifiers without PFC, x100
static const uint16_t grid_typical_form[] = {
    [GRID_SUPPLY_SINGLE]  = 180,
    [GRID_SUPPLY_DOUBLER] = 200,
    [GRID_SUPPLY_THREE]   = 130,
};

/*
 * The limiter turns the primary current down, not the duty: grid_scale (0..1000) is the top of the current limit the
 * pulses may get, as a fraction of max_tr_current. SigGen_queuePulse (SignalGenerator.c) maps each pulse's volume
 * onto min_tr_current .. max_tr_current * grid_scale instead of min_tr_current .. max_tr_current, so notes keep their
 * timing, ontime and duty and only get quieter. The external interrupter gets the lowered limit directly
 * (ct1_dac_val[0]). grid_scale can't go below min_tr_current / max_tr_current (grid_floor_scale()).
 *
 * The controller works on ln(grid_scale): the line current grows roughly with the current limit to the power 1..2
 * (a pulse cut at the limit has an energy that goes with the limit squared, as long as the limit is reached), so in
 * log units the loop gain is about the same at any scale. Every 100 ms, with e = ln(limit / estimated line current):
 * - over the limit (e < 0): the integrator goes down by GRID_KI * e * 0.1 s, the output by another GRID_KP * e
 *   (a proportional part, only downwards), so a step over the limit is answered at once and then integrated away;
 * - within GRID_BAND below the limit: nothing changes (no hunting around the limit);
 * - further below: the integrator comes back up by GRID_KI * e * 0.1 s, but at most GRID_RECOVER_MAX per tick, so
 *   the volume returns smoothly (about 7 s from a quarter of the current to full) instead of pumping.
 * The measurement behind it (bus current filter about 12 ms, then the 1/2 average per tick, about 0.15 s) is fast
 * against the loop (crossover about 2..4 rad/s), so it settles without a steady oscillation.
 * Dead zone: a note whose own peak (V_bus * ontime / L) stays below the current limit gets no quieter until the limit
 * comes down to that peak. So on an overload the integrator starts at the highest primary peak measured (CT1) in the
 * last 100 ms if that is lower, instead of walking down through the part of the range that does nothing.
 * Going down only while pulses are fired with the bus ready: line current while charging or idle isn't the pulses'.
 *
 * There is no way below the floor: if the line current is still over the limit with the current at min_tr_current,
 * operation is stopped with an alarm and the fuse fault bit (sysfault.fuse), like the breaker trips below.
 * QCW coils keep what they had: the ramp top is scaled (qcw.c), a running QCW pulse is stopped while over the limit,
 * and at the floor the scale is 0 (qcw_start refuses), without the floor trip.
 */
#define GRID_KI            2.0f     //1/s, integrating gain on ln(grid_scale)
#define GRID_KP            0.3f     //proportional gain on ln(grid_scale), only downwards
#define GRID_BAND          0.05f    //no change while the line current is less than 5 % below the limit
#define GRID_RECOVER_MAX   0.02f    //ln(grid_scale) per tick: at most +2 % per 100 ms
#define GRID_PEAK_MARGIN   1.02f    //integrator start on an overload: this much above the measured peak
#define GRID_FLOOR_OVER    1.03f    //at the floor and this much over the limit ...
#define GRID_FLOOR_TRIP_MS 1500u    //... for this long (counts down again while not): trip
#define GRID_QCW_FLOOR     10u      //QCW coils: the integrator's floor (1 %); the output is 0 there

static volatile uint16_t grid_scale = GRID_SCALE_MAX;
static volatile uint8_t grid_tripped = 0;
//Integrator: ln(grid_scale / GRID_SCALE_MAX), <= 0
static float grid_ln_int = 0.0f;
static uint16_t grid_floor_ms = 0;
//Thermal state of the breaker model, in x^2 (steady state at a constant x: x^2)
static float grid_heat = 0.0f;
static float grid_i_est = 0.0f;
static uint16_t grid_instant_ms = 0;

static const grid_breaker_t *grid_breaker(void){
    uint8_t type = configuration.grid_breaker;
    return &grid_breakers[type <= GRID_BREAKER_US ? type : GRID_BREAKER_B];
}

static uint8_t grid_supply(void){
    return configuration.grid_supply <= GRID_SUPPLY_THREE ? configuration.grid_supply : GRID_SUPPLY_SINGLE;
}

const char *grid_regulator_breaker_name(void){
    return grid_breaker()->name;
}

const char *grid_regulator_supply_name(void){
    return grid_supplies[grid_supply()];
}

uint16_t grid_regulator_form_x100(void){
    return configuration.grid_form ? configuration.grid_form : grid_typical_form[grid_supply()];
}

/** RMS line current per phase in A, from the measured average bus current */
static float grid_line_current(void){
    int32_t bus_i = tsk_analog_bus_i_avg_dA();
    if(bus_i < 0) bus_i = 0;
    return (float)bus_i / 10.0f * grid_supply_factor[grid_supply()] * (float)grid_regulator_form_x100() / 100.0f;
}

/** Lowest grid_scale: the current limit at min_tr_current (in DAC counts, rounded up, as the pulses get it) */
static uint16_t grid_floor_scale(void){
    if(configuration.is_qcw) return GRID_QCW_FLOOR;
    if(params.max_tr_cl_dac_val == 0) return GRID_SCALE_MAX;
    uint32_t floor = ((uint32_t)params.min_tr_cl_dac_val * GRID_SCALE_MAX + params.max_tr_cl_dac_val - 1u) /
                     params.max_tr_cl_dac_val;
    if(floor < 1u) floor = 1u;
    return floor > GRID_SCALE_MAX ? GRID_SCALE_MAX : (uint16_t)floor;
}

uint8_t grid_regulator_cap_dac(void){
    uint32_t cap = ((uint32_t)params.max_tr_cl_dac_val * grid_regulator_get_scale()) / GRID_SCALE_MAX;
    if(cap < params.min_tr_cl_dac_val) cap = params.min_tr_cl_dac_val;
    if(cap > params.max_tr_cl_dac_val) cap = params.max_tr_cl_dac_val;
    return (uint8_t)cap;
}

static void grid_trip(const char *reason){
    if(grid_tripped) return;
    grid_tripped = 1;
    grid_scale = 0;
    tt.n.i2t_i.value = 100;
    tt.n.grid_i.value = (int32_t)(grid_i_est * 10.0f);
    tt.n.grid_scale.value = 0;
    //shown as the "Fuse" fault; cleared by "kill reset" (reset_fault) or "grid reset"
    sysfault.fuse = 1;
    alarm_push_scaled(ALM_PRIO_CRITICAL, reason, (int32_t)(grid_i_est * 10.0f), 10, TT_UNIT_A);
    interrupter_kill();
    bus_command = BUS_COMMAND_OFF;
}

void grid_regulator_reset(void){
    grid_scale = GRID_SCALE_MAX;
    grid_tripped = 0;
    grid_ln_int = 0.0f;
    grid_floor_ms = 0;
    grid_heat = 0.0f;
    /* Keep the current estimate available when the limiter is enabled or reconfigured, so the display does not
     * have to ramp up from zero again. */
    grid_i_est = grid_line_current();
    grid_instant_ms = 0;
    tt.n.i2t_i.value = 0;
    tt.n.grid_i.value = 0;
    tt.n.grid_scale.value = 1000;
    //the external interrupter gets the full current limit back (as interrupter_update_ext sets it)
    if(configuration.ext_interrupter && !configuration.is_qcw && ct1_dac_val[1] != params.max_tr_cl_dac_val){
        interrupter_setExtLimit(params.max_tr_cl_dac_val);
    }
}

uint16_t grid_regulator_get_scale(void){
    return grid_tripped ? 0 : grid_scale;
}

uint8_t grid_regulator_is_tripped(void){
    return grid_tripped;
}

/** Highest primary peak of the last tick as a grid_scale (DAC counts / max_tr_cl_dac_val), 0 if none */
static uint16_t grid_measured_peak_scale(void){
    uint32_t counts = interrupter_takePrimaryPeak();
    if(counts == 0 || params.max_tr_cl_dac_val == 0) return 0;
    //ADC counts -> A as CT1_Get_Current, A -> DAC counts as configure_CT1: the CT ratio and burden cancel out
    float dac = (float)ADC_peak_CountsTo_mVolts((int32_t)counts) / (float)(DAC_VOLTS_PER_STEP * 1000);
    float scale = dac * (float)GRID_SCALE_MAX / (float)params.max_tr_cl_dac_val;
    if(scale < 1.0f) return 0;
    return scale > (float)GRID_SCALE_MAX ? GRID_SCALE_MAX : (uint16_t)scale;
}

void grid_regulator_update(void){
    if(configuration.grid_fuse == 0){
        grid_regulator_reset();
        return;
    }
    uint16_t peak_scale = grid_measured_peak_scale();
    if(grid_tripped) return;

    const grid_breaker_t *breaker = grid_breaker();
    /* A 100 ms loop with a 1/2 EMA gives roughly a 0.15 s time constant on top of the bus current average. */
    grid_i_est += (grid_line_current() - grid_i_est) / 2.0f;

    float rated = (float)configuration.grid_fuse;
    float i_limit = rated * (float)configuration.grid_margin / 100.0f;
    float x = grid_i_est / rated;
    float x_instant = breaker->x_mag * GRID_INSTANT_FRACTION;
    uint16_t floor_scale = grid_floor_scale();
    float ln_floor = logf((float)floor_scale / (float)GRID_SCALE_MAX);
    uint8_t ready = tt.n.bus_status.value == BUS_READY;
    //pulses are fired: only then is the line current theirs, and only then can it be turned down
    uint8_t firing = ready && tt.n.dutycycle.value > 0;
    uint8_t at_floor = 0;

    if(x > x_instant){
        /* Near the instant trip: straight down to min_tr_current (the trip below follows if that isn't enough);
         * QCW coils to 0 as before (qcw_start refuses then) */
        grid_ln_int = ln_floor;
        grid_scale = configuration.is_qcw ? 0 : floor_scale;
        if(grid_instant_ms == 0){
            alarm_push_scaled(ALM_PRIO_WARN, "GRID: Near the breaker's instant trip, current cut", (int32_t)(grid_i_est * 10.0f), 10, TT_UNIT_A);
        }
    }else if(ready){
        float e = logf(i_limit / (grid_i_est > 0.01f ? grid_i_est : 0.01f));
        float out = grid_ln_int;
        if(e < 0.0f){
            if(firing){
                //dead zone: start from the measured peak if that is lower
                if(peak_scale){
                    float ln_peak = logf((float)peak_scale * GRID_PEAK_MARGIN / (float)GRID_SCALE_MAX);
                    if(ln_peak < grid_ln_int) grid_ln_int = ln_peak;
                }
                grid_ln_int += GRID_KI * GRID_DT_S * e;
                out = grid_ln_int + GRID_KP * e;
            }
        }else if(e > -logf(1.0f - GRID_BAND)){
            float up = GRID_KI * GRID_DT_S * e;
            grid_ln_int += up > GRID_RECOVER_MAX ? GRID_RECOVER_MAX : up;
            out = grid_ln_int;
        }
        //anti-windup: the integrator stays within the output range
        if(grid_ln_int > 0.0f) grid_ln_int = 0.0f;
        if(grid_ln_int < ln_floor) grid_ln_int = ln_floor;
        if(out >= 0.0f){
            grid_scale = GRID_SCALE_MAX;
        }else if(out <= ln_floor){
            //QCW coils: 0 at the floor, as the old limiter could reach (qcw_start refuses, the ramp top is 0)
            grid_scale = configuration.is_qcw ? 0 : floor_scale;
            at_floor = 1;
        }else{
            float s = expf(out) * (float)GRID_SCALE_MAX + 0.5f;
            grid_scale = s > (float)GRID_SCALE_MAX ? GRID_SCALE_MAX : (s < (float)floor_scale ? floor_scale : (uint16_t)s);
        }
    }
    //the external interrupter's pulses don't come from the signal generator: their limit is set here
    if(configuration.ext_interrupter && !configuration.is_qcw) interrupter_setExtLimit(grid_regulator_cap_dac());

    /* Thermal model: first order towards x^2, trips at x_hold^2 */
    float x_ref2 = breaker->x_ref * breaker->x_ref;
    float x_hold2 = breaker->x_hold * breaker->x_hold;
    float tau = breaker->t_ref / logf(x_ref2 / (x_ref2 - x_hold2));
    float target = x * x;
    if(target > grid_heat){
        grid_heat += (target - grid_heat) * (1.0f - expf(-GRID_DT_S / tau));
    }else{
        grid_heat += (target - grid_heat) * (1.0f - expf(-GRID_DT_S / (tau * GRID_COOL_SLOWER)));
    }

    /* Publish the measurements before any trip return so the terminal still shows the overload that caused the
     * trip. */
    int32_t pct = (int32_t)((grid_heat * 100.0f) / x_hold2);
    if(pct < 0) pct = 0;
    if(pct > 100) pct = 100;
    tt.n.i2t_i.value = pct;
    tt.n.grid_i.value = (int32_t)(grid_i_est * 10.0f);
    tt.n.grid_scale.value = grid_scale;

    if(grid_heat >= x_hold2){
        grid_trip("GRID: Breaker thermal limit reached");
        return;
    }

    if(x > x_instant){
        if(grid_instant_ms < 60000u) grid_instant_ms += TSK_DUTY_PERIOD_MS;
        if(grid_instant_ms >= GRID_INSTANT_TRIP_MS){
            grid_trip("GRID: Breaker instant trip level");
            return;
        }
    }else{
        grid_instant_ms = 0;
    }

    /* At min_tr_current and still over the limit: there is no way further down */
    if(at_floor && firing && !configuration.is_qcw && grid_i_est > i_limit * GRID_FLOOR_OVER){
        grid_floor_ms += TSK_DUTY_PERIOD_MS;
        if(grid_floor_ms >= GRID_FLOOR_TRIP_MS){
            grid_trip("GRID: Line current still too high at minimum primary current");
            return;
        }
    }else if(grid_floor_ms >= TSK_DUTY_PERIOD_MS){
        grid_floor_ms -= TSK_DUTY_PERIOD_MS;
    }

    /* QCW pulses are not current-scaled per pulse; stop the pulse if it is over the limit. */
    if(INT_QCW_ACTIVE && grid_i_est > i_limit){
        qcw_stop();
    }
}

/*
 * Primary RMS current: the pulses' peak^2 * on-time (interrupter.c) per 100 ms as a mean square, averaged
 * exponentially over prim_rms_tau. As if every pulse were a sine with its measured peak.
 */
static float primary_ms_avg = 0.0f;

static void primary_rms_update(void){
    uint64_t squares = interrupter_takePrimarySquares();
    //counts^2 * us over the period, halved for the sine
    float ms_counts = (float)squares / (2.0f * (float)TSK_DUTY_PERIOD_MS * 1000.0f);
    float rms_counts = sqrtf(ms_counts);
    //as CT1_Get_Current: mV * ratio / burden / 100 = A
    float amps = 0.0f;
    if(configuration.ct1_burden){
        amps = (float)ADC_peak_CountsTo_mVolts((int32_t)(rms_counts + 0.5f)) * (float)configuration.ct1_ratio /
               (float)configuration.ct1_burden / 100.0f;
    }
    if(amps < 0.0f) amps = 0.0f;
    float tau_s = (float)configuration.prim_rms_tau / 10.0f;
    if(tau_s < 0.1f) tau_s = 0.1f;
    float alpha = 1.0f - expf(-((float)TSK_DUTY_PERIOD_MS / 1000.0f) / tau_s);
    primary_ms_avg += (amps * amps - primary_ms_avg) * alpha;
    tt.n.primary_rms.value = (int32_t)(sqrtf(primary_ms_avg) * 10.0f + 0.5f);
}

void tsk_duty_task(void *pvParameters) {
	OnTimeCounter_Start();
    
    while(1){
        vTaskDelay(pdMS_TO_TICKS(TSK_DUTY_PERIOD_MS));
        
        //read and reset counters
        uint32_t onTime_us = 0xffffff - OnTimeCounter_ReadCounter();
        
        OnTimeCounter_WriteCounter(0xffffff);
        // dutycycle := onTime_us / period
        // the period is 1000 times slower
        // to get the scaling (0,1% resolution) we do dutycycle * 1000
        // together with fixed point division that results in
        //      
        //      dutycycleScaled := (onTime_us * 1000) / ((TSK_DUTY_PERIOD_MS * 1e6) / 1000)
        
        tt.n.dutycycle.value = (onTime_us * 1000) / ((TSK_DUTY_PERIOD_MS * 1e6) / 1000);
        grid_regulator_update();
        primary_rms_update();
       
    }
}

void tsk_duty_Start(void) {
	xTaskCreate(tsk_duty_task, "Duty", STACK_DUTY, NULL, PRIO_DUTY, NULL);
}
