#include "tsk_sim.h"


#include "FreeRTOS.h"
#include "qcw.h"
#include "task.h"
#include "queue.h"

#include "tasks/tsk_analog.h"
#include "tasks/grid_limit.h"
#include "semphr.h"
#include "telemetry.h"
#include "interrupter.h"
#include "cli_common.h"
#include "cli_basic.h"
#include "clock.h"
#include "SignalGenerator.h"
#include "ZCDtoPWM.h"
#include "sim_hw.h"
#include "tsk_sim.h"
#include "RingBuffer/include/RingBuffer.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BUS_CHARGE 4000
#define MAINS_FREQ 50.0
/*
 * The ADC buffer contains 25 samples at 32 kHz, i.e. 0.78 ms of simulated
 * time.  Delaying 10 ms per buffer made the bus voltage, bus current and
 * therefore the grid estimate run ~12.8x slower than real time.  Use one
 * tick per buffer so the model runs close to real time.
 */
#define SIM_ADC_TASK_DELAY_MS 1
#define BUS_RC_TIME_CONSTANT 0.1  // RC time constant in seconds (adjust for desired charge speed)

static int bus_charge = 0;
static int bus_i = 0;
static float sine_phase = 0.0;
static float bus_voltage = 0.0;  // Current bus voltage (smoothed)

/*
 * UD3SIM_BUS_MAX_V=<volts>: the bus can't charge above this voltage: 0 = a short on the bus, a few volts = a partial
 * short that stalls it (tests of charge_timeout). Unset: no limit.
 */
static float sim_bus_max_counts(void){
	static int init = 0;
	static float volts = -1.0f;
	if(!init){
		init = 1;
		const char *v = getenv("UD3SIM_BUS_MAX_V");
		if(v && *v) volts = (float)atof(v);
	}
	if(volts < 0.0f) return -1.0f;
	//inverse of read_bus_mv()
	return volts * 1000.0f * (float)(BUSV_R_BOT * 819 / 1000) / (float)(configuration.r_top + BUSV_R_BOT);
}

static void sim_bus_clamp(void){
	float max = sim_bus_max_counts();
	if(max >= 0.0f && bus_voltage > max) bus_voltage = max;
}

/*
 * UD3SIM_BUS_LOG=<file>: one line per change of the bus status, the bus command or the two relays, and every 250 ms:
 * "B t=<ms> st=<bus_status> cmd=<bus_command> r1=<charge relay> r2=<charge end relay> v=<bus_v>".
 */
static void sim_bus_log(void){
	static FILE *log = NULL;
	static int init = 0;
	static int last[4] = {-1, -1, -1, -1};
	static TickType_t last_t = 0;
	if(!init){
		init = 1;
		const char *path = getenv("UD3SIM_BUS_LOG");
		if(path && *path){
			log = fopen(path, "w");
			if(log) setvbuf(log, NULL, _IOLBF, 0);
		}
	}
	if(!log) return;
	int now[4] = {tt.n.bus_status.value, bus_command, relay_read_bus() ? 1 : 0, relay_read_charge_end() ? 1 : 0};
	TickType_t t = xTaskGetTickCount();
	if(memcmp(now, last, sizeof(now)) == 0 && (TickType_t)(t - last_t) < pdMS_TO_TICKS(250)) return;
	memcpy(last, now, sizeof(now));
	last_t = t;
	fprintf(log, "B t=%lu st=%d cmd=%d r1=%d r2=%d v=%d\n", (unsigned long)(t * portTICK_PERIOD_MS), now[0], now[1], now[2],
	        now[3], (int)tt.n.bus_v.value);
}

/*
 * Simplified primary-current model.
 *
 * A DRSSTC primary current ramps roughly as V_bus * t_on / L_pri during a
 * burst. We use that as the per-pulse peak, clamp it to the DAC current
 * limit configured by the firmware, and hold the peak with a fast attack
 * and slower decay so the normal telemetry path sees a realistic value.
 */
#define SIM_PRIMARY_L_HENRY   70e-6f
#define SIM_PRIMARY_ATTACK    0.45f
#define SIM_PRIMARY_DECAY     0.12f

static float sim_primary_current_amps = 0.0f;

static float sim_current_limit_amps(uint8_t dac){
	if(configuration.ct1_ratio == 0 || configuration.ct1_burden == 0) return 0.0f;
	// Inverse of the DAC calculation in configure_CT1().
	return ((float)dac * DAC_VOLTS_PER_STEP * 10.0f * (float)configuration.ct1_ratio) / (float)configuration.ct1_burden;
}

static void update_primary_current(void){
	//A one-shot pulse (autotune/oneshot) owns the detector until it is read.
	if(sim_hw_primary_hold_active()) return;
	float target = 0.0f;
	bool active = false;
	float on_time_us = (float)SigGen_getPeakPulseWidth();

	if(QCW_enable_Control && ramp.index < QCW_RAMP_SAMPLES){
		float limit = sim_current_limit_amps(ct1_dac_val[2]);
		target = limit * ((float)ramp.data[ramp.index] / 255.0f);
		active = true;
	}else if(param.synth != SYNTH_OFF && tt.n.midi_voices.value > 0 &&
	         on_time_us > 0.0f && tt.n.bus_v.value > 0){
		float peak = (float)tt.n.bus_v.value * on_time_us * 1e-6f / SIM_PRIMARY_L_HENRY;
		float limit = sim_current_limit_amps(ct1_dac_val[1]);
		if(limit <= 0.0f) limit = (float)configuration.max_tr_current;
		target = (peak < limit) ? peak : limit;
		active = true;
	}

	// A latched fault or a killed output must decay to zero.
	if(system_fault_Control == 0) active = false;
	if(!active) target = 0.0f;

	float alpha = (target > sim_primary_current_amps) ? SIM_PRIMARY_ATTACK : SIM_PRIMARY_DECAY;
	sim_primary_current_amps += (target - sim_primary_current_amps) * alpha;
	if(sim_primary_current_amps < 0.5f) sim_primary_current_amps = 0.0f;

	// Convert amperes back to the 12-bit ADC_peak counts using the same
	// ct1_ratio/ct1_burden calibration the firmware applies.
	float counts = 0.0f;
	if(configuration.ct1_ratio > 0){
		counts = sim_primary_current_amps * (float)configuration.ct1_burden * 100.0f / (float)configuration.ct1_ratio;
	}
	if(counts > 4095.0f) counts = 4095.0f;
	sim_hw_set_primary_current_counts((uint16_t)(counts + 0.5f));
}

/*
 * UD3SIM_BUS_MODEL=pulses: a bus current that follows the pulses that are actually fired (for the grid limiter).
 *
 * Off by default (then everything below is unused and the simulator behaves as before). With it, the signal generator's
 * pulses are taken from its buffer in time order, as the pulse timer ISR does (SigGen_PulseTimerISR), and fired with
 * interrupter_oneshotRaw. Each pulse: peak I_p = min(V_bus * t_on / L, current limit of its DAC value), the pulse ends at
 * I_p, and it takes E = L * I_p^2 / pi from the bus (a bridge driving a linearly growing resonant current: power
 * V * |i|, mean |i| over the ramp (2/pi) * I_p / 2, ramp time I_p * L / V). So the bus current goes with the square of
 * the pulse current and with the pulse rate: the non-linear plant the limiter has to regulate. The bus current is the
 * energy of the pulses since the last ADC buffer / V_bus / one tick (one buffer per tick, see SIM_ADC_TASK_DELAY_MS),
 * through a 10 ms low pass for the bus capacitors; no mains ripple, no rectifier waveform. The CT1 peak detector gets
 * I_p, the on-time counter (duty) the pulses' on-times.
 *   UD3SIM_BUS_MODEL=pulses     this model
 *   UD3SIM_PULSE_L_UH=70        L in uH (default: the 70 uH of the primary current model above)
 */
static int sim_bus_pulses = -1;
static float sim_pulse_l = SIM_PRIMARY_L_HENRY;
static volatile float sim_pulse_energy_j = 0.0f;   //since the last ADC buffer
static float sim_pulse_bus_amps = 0.0f;            //rectifier current (low pass of the pulses' bus current)
static uint64_t sim_pulse_clock = 0;                //32 MHz counts of the last fired pulse
static int sim_pulse_held = 0;
static SigGen_pulseData_t sim_pulse_next;

static int sim_bus_model_pulses(void){
	if(sim_bus_pulses < 0){
		const char *mode = getenv("UD3SIM_BUS_MODEL");
		sim_bus_pulses = (mode && strcmp(mode, "pulses") == 0) ? 1 : 0;
		const char *l = getenv("UD3SIM_PULSE_L_UH");
		if(l && atof(l) > 0) sim_pulse_l = (float)atof(l) * 1e-6f;
	}
	return sim_bus_pulses;
}

static void sim_fire_pulse(const SigGen_pulseData_t *pulse){
	if(pulse->onTime <= 0 || pulse->current <= 0) return;
	if(configuration.ext_interrupter || configuration.is_qcw) return;
	uint32_t pw = (uint32_t)pulse->onTime;
	if(pw > configuration.max_tr_pw) pw = configuration.max_tr_pw;
	uint32_t dac = (uint32_t)pulse->current;
	if(dac > params.max_tr_cl_dac_val) dac = params.max_tr_cl_dac_val;
	//as SigGen_PulseTimerISR: the interrupter fires it (and accounts the previous pulse's CT1 peak)
	interrupter_oneshotRaw(pw, dac);
	float v = (float)tt.n.bus_v.value;
	if(v < 1.0f) return;
	float cap = sim_current_limit_amps((uint8_t)dac);
	float ramp = v * (float)pw * 1e-6f / sim_pulse_l;
	float peak = ramp < cap ? ramp : cap;
	taskENTER_CRITICAL();
	sim_pulse_energy_j += sim_pulse_l * peak * peak / (float)M_PI;
	OnTimeCounter_WriteCounter(OnTimeCounter_ReadCounter() - pw);
	taskEXIT_CRITICAL();
	float counts = peak * (float)configuration.ct1_burden * 100.0f / (float)configuration.ct1_ratio;
	if(counts > 4095.0f) counts = 4095.0f;
	sim_hw_set_primary_current_counts((uint16_t)(counts + 0.5f));
}

int sim_bus_pulses_consume(SigGen_taskData_t *data, SigGen_pulseData_t *readPulse){
	if(!sim_bus_model_pulses()) return 0;
	uint64_t now = (uint64_t)xTaskGetTickCount() * 32000u;
	//the timer was stopped (SigGen_killAudio): the loaded pulse never fires
	if(!(interrupterTimebase_ReadControlRegister() & interrupterTimebase_CTRL_ENABLE)) sim_pulse_held = 0;
	//an idle timer starts counting when it gets the next pulse
	if(!sim_pulse_held && sim_pulse_clock < now) sim_pulse_clock = now;
	if(!sim_pulse_held && (readPulse->period != 0 || readPulse->onTime != 0)){
		sim_pulse_next = *readPulse;
		sim_pulse_held = 1;
	}
	readPulse->period = readPulse->onTime = readPulse->current = 0;
	uint64_t end = now + 32000u;
	for(;;){
		SigGen_pulseData_t next;
		if(sim_pulse_held){
			next = sim_pulse_next;
		}else if(RingBuffer_read(data->pulseBuffer, (void*)&next, 1) == 1){
			data->bufferLengthInCounts -= next.period;
		}else{
			break;
		}
		if(sim_pulse_clock + (uint64_t)next.period >= end){
			sim_pulse_next = next;
			sim_pulse_held = 1;
			break;
		}
		sim_pulse_held = 0;
		sim_pulse_clock += (uint64_t)next.period;
		sim_fire_pulse(&next);
	}
	//buffer empty and nothing loaded: the ISR stops the timer, the task starts it again with the next pulse
	if(!sim_pulse_held){
		interrupterTimebase_WriteControlRegister(interrupterTimebase_ReadControlRegister() & ~interrupterTimebase_CTRL_ENABLE);
	}
	return 1;
}

static void populate_buffer(adc_sample_t* ptr){
	if(sim_bus_model_pulses()){
		//bus current from the fired pulses (above); the CT1 peak is set per pulse
		float v = (float)tt.n.bus_v.value;
		taskENTER_CRITICAL();
		float energy = sim_pulse_energy_j;
		sim_pulse_energy_j = 0.0f;
		taskEXIT_CRITICAL();
		float amps = (v > 1.0f) ? energy / v / ((float)SIM_ADC_TASK_DELAY_MS / 1000.0f) : 0.0f;
		/* CT2 sits between the rectifier and the bus capacitors: the capacitors take the pulses, the rectifier refills
		 * them over the next half waves. A 10 ms low pass stands in for that (and keeps a buffer the analog task
		 * skips from mattering). */
		sim_pulse_bus_amps += (amps - sim_pulse_bus_amps) * 0.095f;
		bus_i = (params.idc_ma_count > 0) ? (int)(sim_pulse_bus_amps * 1000.0f / (float)params.idc_ma_count + 0.5f) : 0;
		float dt = 1.0 / ADC_SAMPLE_CLK;
		float alpha = dt / (BUS_RC_TIME_CONSTANT + dt);
		float bus_target = (tt.n.bus_status.value == BUS_READY || tt.n.bus_status.value == BUS_CHARGING) ? MAX_BUS_CHARGE : 0;
		for(int i = 0; i<ADC_BUFFER_CNT;i++){
			float rectified_sine = fabs(sin(sine_phase));
			bus_voltage += (bus_target * rectified_sine - bus_voltage) * alpha;
			sim_bus_clamp();
			sine_phase += 2.0 * M_PI * MAINS_FREQ / ADC_SAMPLE_CLK;
			if (sine_phase >= 2.0 * M_PI) sine_phase -= 2.0 * M_PI;
			ptr[i].v_bus = (int)bus_voltage;
			ptr[i].i_bus = bus_i;
		}
		xSemaphoreGive(adc_ready_Semaphore);
		return;
	}
	update_primary_current();
	float bus_target = 0.0;
	
	if (tt.n.bus_status.value == BUS_READY) {
		bus_target = MAX_BUS_CHARGE;
	} else if (tt.n.bus_status.value == BUS_CHARGING) {
		bus_target = MAX_BUS_CHARGE;
	} else {
		bus_target = 0;
	}
	
	// RC charging simulation: V(t) = V_target * (1 - e^(-t/RC))
	// Using discrete exponential smoothing: V_new = V_old + (V_target - V_old) * alpha
	// where alpha = dt / (RC + dt) approximates RC charging
	float dt = 1.0 / ADC_SAMPLE_CLK;
	float alpha = dt / (BUS_RC_TIME_CONSTANT + dt);
	
	if(tt.n.midi_voices.value && system_fault_Control){
		/* Follow the limited pulse width, not the raw parameter: the duty
		 * compressor acts on limitedPulseWidth_us. The grid limiter turns the pulse current down instead: the
		 * energy per pulse goes with the current squared. */
		uint32_t on_time_us = SigGen_getPeakPulseWidth();
		float on_time_counts = (((55000 - param.pwd)/1000) * (float)on_time_us)/10;
		bus_i = on_time_counts * ((float)tt.n.bus_v.value / 493.0);
		uint16_t grid_scale = grid_regulator_get_scale();
		if(grid_scale < 1000u){
			float s = (float)grid_scale / 1000.0f;
			bus_i = (int)((float)bus_i * s * s);
		}
		OnTimeCounter_WriteCounter(0xffffff - (uint32_t)on_time_counts);
	}else{
		bus_i = 0;
	}
	
	for(int i = 0; i<ADC_BUFFER_CNT;i++){
		// Update bus voltage with RC charging behavior
		float rectified_sine = fabs(sin(sine_phase));
		float instantaneous_target = bus_target * rectified_sine;
		bus_voltage += (instantaneous_target - bus_voltage) * alpha;
		sim_bus_clamp();
		
		sine_phase += 2.0 * M_PI * MAINS_FREQ / ADC_SAMPLE_CLK;
		if (sine_phase >= 2.0 * M_PI) {
			sine_phase -= 2.0 * M_PI;
		}
		
		ptr[i].v_bus = (int)bus_voltage;
		ptr[i].i_bus = bus_i;
	}
	xSemaphoreGive(adc_ready_Semaphore);
}

static bool read_buffer_0 = false;

adc_sample_t* tsk_analog_get_readable_buffer() {
    return read_buffer_0 ? ADC_sample_buf_0 : ADC_sample_buf_1;
}

void tsk_sim(void *pvParameters) {
	while(1){
		if(adc_ready_Semaphore){
			if(!read_buffer_0){
				populate_buffer(ADC_sample_buf_0);
			}else{
				populate_buffer(ADC_sample_buf_1);		
			}
            read_buffer_0 = !read_buffer_0;
		}
		sim_hw_log_ext();
		sim_bus_log();

		vTaskDelay(pdMS_TO_TICKS(SIM_ADC_TASK_DELAY_MS));
	}
}

void sim_isr_synth() {
    uint32_t r = SG_Timer_ReadCounter();
	for(int i=0;i<20;i++){
		clock_tick();
	}
    if(QCW_enable_Control){
        qcw_handle();
        return;
    }
    // TODO do we need to call anything here now? Probably not?
}

void tsk_sim_isr(void *pvParameters) {
	while(1){
	
		sim_isr_synth();
		vTaskDelay(1);
	}
}


xTaskHandle tsk_sim_TaskHandle;
xTaskHandle tsk_sim_isr_TaskHandle;



static int tsk_sim_started = 0;


void tsk_sim_Start(){
	
	
	if(!tsk_sim_started){
		

		xTaskCreate(tsk_sim, "SIM", 1024, NULL, 3, &tsk_sim_TaskHandle);
		xTaskCreate(tsk_sim_isr, "SIM_ISR", 1024, NULL, 3, &tsk_sim_isr_TaskHandle);

	}
	
}



