/*
 * UD3
 *
 * Copyright (c) 2018 Jens Kerrinnes
 * Copyright (c) 2015 Steve Ward
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

/**
 * @file cli_common.c
 * @brief CLI parameter system implementation for UD3
 *
 * Implements configuration management, parameter callbacks, and command handlers
 * for the UD3 Tesla coil controller CLI interface.
 */

#include "cli_common.h"
#include "ZCDtoPWM.h"
#include "autotune.h"
#include "interrupter.h"
#include "clock.h"
#include "hardware.h"
#include "telemetry.h"
#include <project.h>
#include <stdint.h>
#include <stdlib.h>
#include "helper/printf.h"
#include "helper/debug.h"

#include "cyapicallbacks.h"
#include <cytypes.h>

#include "tasks/tsk_analog.h"
#include "tasks/tsk_overlay.h"
#include "tasks/tsk_priority.h"
#include "tasks/tsk_midi.h"
#include "tasks/tsk_cli.h"
#include "tasks/tsk_min.h"
#include "tasks/tsk_fault.h"
#include "tasks/tsk_hwGauge.h"
#include "tasks/grid_limit.h"
#include "min_id.h"
#include "helper/teslaterm.h"
#include "math.h"
#include "alarmevent.h"
#include "version.h"
#include "qcw.h"
#include "system.h"
#include "SidFilter.h"
#include "MidiProcessor.h"
#include "TTerm.h"

#include "helper/digipot.h"


/** @brief Suppress unused variable warnings */
#define UNUSED_VARIABLE(N) \
	do {                   \
		(void)(N);         \
	} while (0)
        
/**
 * @name Parameter Change Callbacks
 * @{
 */
	
/** @brief Callback for configuration parameters (halt, reconfigure, restart) */
uint8_t callback_ConfigFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Default callback (no action) */
uint8_t callback_DefaultFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for autotune parameters (validates start < end) */
uint8_t callback_TuneFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for Teslaterm update params (validates current limits) */
uint8_t callback_TTupdateFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for offtime parameter */
uint8_t callback_OfftimeFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for i2t (current-time) parameter */
uint8_t callback_i2tFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for grid limiter parameters */
uint8_t callback_GridFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
uint8_t callback_stereo(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for baudrate change */
uint8_t callback_baudrateFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for SPI speed change */
uint8_t callback_SPIspeedFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback to update parameter visibility */
uint8_t callback_VisibleFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for MCH parameter */
uint8_t callback_MchFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for MCH copy */
uint8_t callback_MchCopyFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for UART inversion option */
uint8_t callback_ivoUART(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @brief Callback for LED inversion option */
uint8_t callback_ivoLED(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle);
/** @} */

/** @brief Update IVO hardware control bits */
void update_ivo();

/** @brief Global configuration instance */
cli_config configuration;
/** @brief Global runtime parameter instance */
cli_parameter param;

/** @brief Highest hw_rev value this firmware knows (2 = 3.1c) */
#define HW_REV_MAX 2

/**
 * @brief Revision the board reports with its straps (VB0-VB5), as an hw_rev value
 * @return 1..HW_REV_MAX: the board reports this revision (hw_rev is fixed to it);
 *         0: none reported (no straps grounded: 3.0 / 3.1a, and QFN boards, which have no straps);
 *         0xFF: straps read a value this firmware doesn't know (hw_rev stays editable)
 */
static uint8_t hw_rev_from_board(void){
    uint8_t bits = SYS_detect_hw_rev();
    if(bits == 0) return 0;
    return bits <= HW_REV_MAX ? bits : 0xFF;
}

/** @brief The board reports a known revision: hw_rev is fixed to it */
static uint8_t hw_rev_locked(void){
    uint8_t rev = hw_rev_from_board();
    return rev != 0 && rev != 0xFF;
}

uint8_t cli_param_refused(const parameter_entry * p, TERMINAL_HANDLE * handle){
    if(p->value == &configuration.hw_rev && hw_rev_locked()){
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
        ttprintf("The board reports revision %s; hw_rev cannot be changed\r\n", SYS_get_rev_string(hw_rev_from_board()));
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
        return pdTRUE;
    }
    return pdFALSE;
}

/**
 * @brief After loading the EEPROM: a revision the board reports wins over the stored hw_rev
 *
 * The stored value is corrected with the next "eeprom save" (or the rewrite for missing parameters).
 * @param announce pdTRUE at start-up: one info alarm when the stored value is replaced or the straps are unknown
 */
static void hw_rev_apply_board(uint8_t announce){
    uint8_t rev = hw_rev_from_board();
    if(rev == 0xFF){
        if(announce) alarm_push(ALM_PRIO_INFO, "HW: Unknown board revision bits, hw_rev is used as set", SYS_detect_hw_rev());
        return;
    }
    if(rev == 0 || configuration.hw_rev == rev) return;
    if(announce) alarm_push(ALM_PRIO_INFO, "HW: hw_rev in the EEPROM replaced by the revision the board reports", configuration.hw_rev);
    configuration.hw_rev = rev;
}

/**
 * @brief UART invert option values
 */
enum uart_ivo{
    UART_IVO_NONE=0,   /**< No inversion */
    UART_IVO_TX=1,     /**< TX inverted only */
    UART_IVO_RX=10,    /**< RX inverted only */
    UART_IVO_RX_TX=11  /**< Both RX and TX inverted */
};


/**
 * @brief Initialize all configuration parameters to default values
 *
 * Sets up default values for all configuration and runtime parameters.
 * Called at startup and when user requests defaults to be loaded.
 */
void init_config(){
    configuration.watchdog = 1;
    configuration.watchdog_timeout = 1000;
    configuration.max_tr_pw = 1000;
    configuration.max_tr_prf = 800;
    configuration.max_qcw_pw = 1000;
    configuration.max_tr_current = 400;
    configuration.min_tr_current = 100;
    configuration.softstart_current = 0;
    configuration.softstart_time = 50;
    configuration.max_qcw_current = 300;
    configuration.temp1_max = 40;
    configuration.temp2_max = 40;
    configuration.ct1_ratio = 600;
    configuration.ct2_ratio = 1000;
    configuration.ct1_burden = 33;
    configuration.ct2_burden = 500;
    configuration.lead_time = 200;
    configuration.start_freq = 630;
    configuration.start_cycles = 3;
    configuration.max_tr_duty = 100;
    configuration.max_qcw_duty = 350;
    configuration.temp1_setpoint = 30;
    configuration.pid_temp_set = 45;
    configuration.pid_temp_mode = 0;
    configuration.pid_temp_p = 0.2;
    configuration.pid_temp_i = 0.2;
    configuration.temp2_setpoint = 30;
    configuration.temp2_mode = 0;
    configuration.ps_scheme = 2;
    configuration.autotune_s = 1;
    configuration.baudrate = 460800;
    configuration.r_top = 500000;
    strncpy(configuration.ud_name,"UD3-Tesla", sizeof(configuration.ud_name));
    configuration.ct2_type = CT2_TYPE_CURRENT;
    configuration.ct2_voltage = 4000;
    configuration.ct2_offset = 0;
    configuration.ct2_current = 0;
    configuration.chargedelay = 1000;
    configuration.charge_timeout = 10;
    configuration.ivo_uart = UART_IVO_NONE;
    configuration.ext_interrupter = 0;
    configuration.pca9685 = 0;
    configuration.max_fb_errors = 0;
    configuration.ivo_led = 0;
    configuration.uvlo_analog = 0;
    
    configuration.min_music_pw = 0;
    configuration.midi_volumescale = 120;
    
    configuration.min_fb_current = 25;
    
    configuration.compressor_attac = 20;
    configuration.compressor_sustain = 44;
    configuration.compressor_release = 20;
    configuration.compressor_maxDutyOffset = 64;
    configuration.compressor_on = 1;

    // Every pan plays at full volume (the values the firmware had fixed before)
    configuration.stereo_position = 64;
    configuration.stereo_width = 127;
    configuration.stereo_slope = 127;

    // Glide time at MIDI CC 5 = 127 (portamento)
    configuration.porta_max = 300;
    configuration.porta_mode = 0;
    
    configuration.ntc_b = 3977;
    configuration.ntc_r25 = 10000;
    
    configuration.idac = 185;
    
    configuration.vdrive = 15.0f;
    
    /* The revision the board reports; none: 0 (3.0 / 3.1a); unknown straps: the newest known, which is how the raw
     * strap value used to act (the code only tests hw_rev > 0 and < 2) */
    configuration.hw_rev = hw_rev_from_board() == 0xFF ? HW_REV_MAX : hw_rev_from_board();
    configuration.autostart = pdFALSE;
    
    configuration.drive_factor = 1.0f;

    configuration.grid_fuse = 0;
    configuration.grid_breaker = GRID_BREAKER_B;
    configuration.grid_supply = GRID_SUPPLY_SINGLE;
    configuration.grid_form = 0;
    configuration.grid_margin = 80;
    configuration.prim_rms_tau = 30;
    grid_regulator_reset();

    for(uint8_t i = 0; i < N_GAUGES; i++){
        configuration.telemetry_gauge[i] = TELEMETRY_LAYOUT_DEFAULT;
    }
    for(uint8_t i = 0; i < N_CHARTS; i++){
        configuration.telemetry_chart[i] = TELEMETRY_LAYOUT_DEFAULT;
    }
    
    interrupter.mod = INTR_MOD_PW;
    
    param.pw = 0;
    param.vol = 0;
    param.burst_on = 0;
    param.burst_off = 500;
    param.tune_start = 400;
    param.tune_end = 1000;
    param.tune_pw = 50;
    param.tune_delay = 50;
    param.offtime = 3;
    
    param.qcw_repeat = 500;
    param.synth = SYNTH_OFF;
    
    param.qcw_holdoff = 0;
    param.qcw_max = 255;
    param.qcw_offset = 0;
    param.qcw_ramp = 200;
    param.qcw_freq = 5000;
    param.qcw_vol = 0;
    param.qcw_pw = 0;
    
    update_ivo();
    
    ramp.changed = pdTRUE;
    qcw_regenerate_ramp();
}

// clang-format off

/**
 * @brief Global parameter table
 *
 * Defines all configurable parameters with their properties:
 * - Parameter type (PARAM_CONFIG = saved to EEPROM, PARAM_DEFAULT = runtime only)
 * - Visibility flag
 * - Name string (used in CLI)
 * - Pointer to variable
 * - Min/max values and divisor for display
 * - Callback function (called when parameter changes)
 * - Help text
 */

parameter_entry confparam[] = {
    //       Parameter Type ,Visible,"Text   "         , Value ptr                     ,Min     ,Max    ,Div    ,Callback Function           ,Help text
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"pw"              , param.pw                      , 0      ,10000  ,0      ,callback_PWFunction         ,"Pulsewidth [us]")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"pwd"             , param.pwd                     , 0      ,60000  ,0      ,callback_PWFunction         ,"Pulse Period [us]")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"vol"             , param.vol                     , 0      ,MAX_VOL,0      ,callback_VolFunction        ,"Volume [0-0xffff]")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"bon"             , param.burst_on                , 0      ,1000   ,0      ,callback_BurstFunction      ,"Burst mode ontime [ms] 0=off")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"boff"            , param.burst_off               , 0      ,1000   ,0      ,callback_BurstFunction      ,"Burst mode offtime [ms]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"tune_start"      , param.tune_start              , 5      ,5000   ,10     ,callback_TuneFunction       ,"Start frequency [kHz]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"tune_end"        , param.tune_end                , 5      ,5000   ,10     ,callback_TuneFunction       ,"End frequency [kHz]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"tune_pw"         , param.tune_pw                 , 0      ,800    ,0      ,NULL                        ,"Tune pulsewidth")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"tune_delay"      , param.tune_delay              , 1      ,200    ,0      ,NULL                        ,"Tune delay")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"offtime"         , param.offtime                 , 3      ,250    ,0      ,callback_PWFunction         ,"Offtime for MIDI")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_ramp"        , param.qcw_ramp                , 1      ,10000  ,100    ,callback_rampFunction       ,"QCW Ramp inc/125us")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_offset"      , param.qcw_offset              , 0      ,255    ,0      ,callback_rampFunction       ,"QCW Ramp start value")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_hold"        , param.qcw_holdoff             , 0      ,255    ,0      ,callback_rampFunction       ,"QCW Ramp time to start ramp [125 us]")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_max"         , param.qcw_max                 , 0      ,255    ,0      ,callback_rampFunction       ,"QCW Ramp end value")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_freq"        , param.qcw_freq                , 0      ,40000  ,10     ,callback_rampFunction       ,"QCW Ramp modulation frequency")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_vol"         , param.qcw_vol                 , 0      ,255    ,0      ,callback_rampFunction       ,"QCW Ramp modulation volume")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_pw"          , param.qcw_pw                  , 0      ,5000   ,100    ,callback_rampFunction       ,"QCW pulse width")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"qcw_repeat"      , param.qcw_repeat              , 0      ,1000   ,0      ,NULL                        ,"QCW pulse repeat time [ms] <100=single shot")
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"synth"           , param.synth                   , 0      ,3      ,0      ,callback_SynthFunction      ,"0=off 1=MIDI 2=SID 3=TR")    
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"sid_hpv_enabled" , SID_filterData.hpvEnabledGlobally, 0      ,1      ,0      ,NULL                     ,"use hpv for playing square sid voices")    
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"sid_noise_volume", SID_filterData.noiseVolume    , 0      ,MAX_VOL,0      ,NULL                        ,"sid noise volume [0-MAX_VOL] = [0-32767]")    
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"sid_ch1_volume"  , SID_filterData.channelVolume[0], 0     ,MAX_VOL,0      ,NULL                        ,"sid channel 1 volume [0-MAX_VOL] = [0-32767]")    
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"sid_ch2_volume"  , SID_filterData.channelVolume[1], 0     ,MAX_VOL,0      ,NULL                        ,"sid channel 2 volume [0-MAX_VOL] = [0-32767]")    
    ADD_PARAM(PARAM_DEFAULT ,pdTRUE ,"sid_ch3_volume"  , SID_filterData.channelVolume[2], 0     ,MAX_VOL,0      ,NULL                        ,"sid channel 3 volume [0-MAX_VOL] = [0-32767]")     
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"watchdog"        , configuration.watchdog        , 0      ,1      ,0      ,callback_ConfigFunction     ,"Watchdog Enable")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"watchdog_timeout", configuration.watchdog_timeout, 1      ,10000  ,0      ,callback_ConfigFunction     ,"Watchdog timeout [ms]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_tr_pw"       , configuration.max_tr_pw       , 0      ,10000  ,0      ,callback_ConfigFunction     ,"Maximum TR PW [uSec]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_tr_prf"      , configuration.max_tr_prf      , 0      ,3000   ,0      ,callback_ConfigFunction     ,"Maximum TR frequency [Hz]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_qcw_pw"      , configuration.max_qcw_pw      , 0      ,5000   ,100    ,callback_ConfigFunction     ,"Maximum QCW PW [ms]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_tr_current"  , configuration.max_tr_current  , 0      ,8000   ,0      ,callback_TTupdateFunction   ,"Maximum TR current [A]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"min_tr_current"  , configuration.min_tr_current  , 0      ,8000   ,0      ,callback_ConfigFunction     ,"Minimum TR current [A]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"softstart_current"      , configuration.softstart_current      , 0      ,8000   ,0      ,callback_TTupdateFunction   ,"Soft start: TR current limit at the start of a pulse [A], at most max_tr_current, 0=off")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"softstart_time"         , configuration.softstart_time         , 5      ,10000  ,0      ,callback_PWFunction         ,"Soft start: time until a pulse gets its full current limit [uSec]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_qcw_current" , configuration.max_qcw_current , 0      ,8000   ,0      ,callback_TTupdateFunction   ,"Maximum QCW current [A]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"temp1_max"       , configuration.temp1_max       , 0      ,100    ,0      ,callback_TTupdateFunction   ,"Max temperature 1 [*C]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"temp2_max"       , configuration.temp2_max       , 0      ,100    ,0      ,NULL                        ,"Max temperature 2 [*C]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct1_ratio"       , configuration.ct1_ratio       , 1      ,5000   ,0      ,callback_TTupdateFunction   ,"CT1 (feedback) [N Turns]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct2_ratio"       , configuration.ct2_ratio       , 1      ,5000   ,0      ,callback_ConfigFunction     ,"CT2 (bus) [N Turns]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct1_burden"      , configuration.ct1_burden      , 1      ,1000   ,10     ,callback_TTupdateFunction   ,"CT1 (feedback) burden [Ohm]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct2_burden"      , configuration.ct2_burden      , 1      ,1000   ,10     ,callback_ConfigFunction     ,"CT2 (bus) burden [Ohm]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct2_type"        , configuration.ct2_type        , 0      ,1      ,0      ,callback_ConfigFunction     ,"CT2 type 0=current 1=voltage")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct2_current"     , configuration.ct2_current     , 0      ,20000  ,10     ,callback_ConfigFunction     ,"CT2 current @ ct_voltage")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct2_voltage"     , configuration.ct2_voltage     , 0      ,5000   ,1000   ,callback_ConfigFunction     ,"CT2 voltage @ ct_current")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ct2_offset"      , configuration.ct2_offset      , 0      ,5000   ,1000   ,callback_ConfigFunction     ,"CT2 offset voltage")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"lead_time"       , configuration.lead_time       , 0      ,4000   ,0      ,callback_ConfigFunction     ,"Lead time [nSec]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"start_freq"      , configuration.start_freq      , 0      ,5000   ,10     ,callback_ConfigFunction     ,"Resonant freq [kHz]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"start_cycles"    , configuration.start_cycles    , 0      ,20     ,0      ,callback_ConfigFunction     ,"Start Cyles [N]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_tr_duty"     , configuration.max_tr_duty     , 1      ,500    ,10     ,callback_ConfigFunction     ,"Max TR duty cycle [%]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_qcw_duty"    , configuration.max_qcw_duty    , 1      ,500    ,10     ,callback_ConfigFunction     ,"Max QCW duty cycle [%]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"temp1_setpoint"  , configuration.temp1_setpoint  , 0      ,100    ,0      ,NULL                        ,"Setpoint for fan [*C]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"pid_temp_set"    , configuration.pid_temp_set    , 0      ,100    ,0      ,NULL                        ,"PID temp setpoint")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"pid_temp_mode"   , configuration.pid_temp_mode   , 0      ,4      ,0      ,NULL                        ,"PID temp mode  0=disabled 1=PID3_Temp1 2=PID4_Temp1 3=PID3_Temp2 4=PID4_Temp2")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"pid_temp_p"      , configuration.pid_temp_p      , 0      ,200    ,0      ,callback_temp_pid           ,"Temperature PI")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"pid_temp_i"      , configuration.pid_temp_i      , 0      ,200    ,0      ,callback_temp_pid           ,"Temperature PI")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"temp2_setpoint"  , configuration.temp2_setpoint  , 0      ,100    ,0      ,NULL                        ,"Setpoint for TH2 [*C] 0=disabled")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"temp2_mode"      , configuration.temp2_mode      , 0      ,4      ,0      ,NULL                        ,"TH2 setpoint mode  0=disabled 1=FAN 3=Relay3 4=Relay4")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ps_scheme"       , configuration.ps_scheme       , 0      ,5      ,0      ,callback_ConfigFunction     ,"Power supply scheme")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"charge_delay"    , configuration.chargedelay     , 1      ,60000  ,0      ,callback_ConfigFunction     ,"Delay for the charge relay [ms]")  
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"charge_timeout"  , configuration.charge_timeout  , 0      ,255    ,0      ,NULL                        ,"Stop charging if the bus is still below 20V after this time [s] 0=off")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"autotune_s"      , configuration.autotune_s      , 1      ,32     ,0      ,NULL                        ,"Number of samples for Autotune")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ud_name"         , configuration.ud_name         , 0      ,0      ,0      ,NULL                        ,"Name of the Coil [15 chars]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"baudrate"        , configuration.baudrate        , 1200   ,4000000,0      ,callback_baudrateFunction   ,"Serial baudrate")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ivo_uart"        , configuration.ivo_uart        , 0      ,11     ,0      ,callback_ivoUART            ,"[RX][TX] 0=not inverted 1=inverted")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"r_bus"           , configuration.r_top           , 100    ,1000000,1000   ,callback_TTupdateFunction   ,"Series resistor of voltage input [kOhm]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ena_ext_int"     , configuration.ext_interrupter , 0      ,2      ,0      ,callback_ext_interrupter    ,"Enable external interrupter 2=inverted")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"qcw_coil"        , configuration.is_qcw          , 0      ,1      ,0      ,NULL                        ,"Is QCW 1=true 0=false")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"pca9685"         , configuration.pca9685         , 0      ,1      ,0      ,NULL                        ,"0=off 1=on")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"max_fb_errors"   , configuration.max_fb_errors   , 0      ,60000  ,0      ,NULL                        ,"0=off, number of feedback errors per second to sysfault")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ntc_b"           , configuration.ntc_b           , 0      ,10000  ,0      ,callback_ntc                ,"NTC beta [k]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ntc_r25"         , configuration.ntc_r25         , 0      ,33000  ,1000   ,callback_ntc                ,"NTC R25 [kOhm]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ntc_idac"        , configuration.idac            , 0      ,2000   ,0      ,callback_ntc                ,"iDAC measured [uA]")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"d_factor"        , configuration.drive_factor    , 0      ,10     ,0      ,callback_ConfigFunction     ,"Factor for drive voltage measurement")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"hwGauge_cfg"     , hwGauges.rawData              , 0      ,0      ,0      ,callback_hwGauge            ,"gauge configs, configure with the \"hwGauge\" command")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"vdrive"          , configuration.vdrive          , 10     ,24     ,0      ,callback_ConfigFunction     ,"Gate drive voltage (needs the R-DAC fitted)")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"ivo_led"         , configuration.ivo_led         , 0      ,1      ,0      ,callback_ivoLED             ,"LED invert option")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"uvlo_analog"     , configuration.uvlo_analog     , 0      ,32000  ,1000   ,NULL                        ,"UVLO from ADC 0=GPIO UVLO")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"hw_rev"          , configuration.hw_rev          , 0      ,2      ,0      ,callback_ConfigFunction     ,"Hardware revision 0=3.0-3.1a 1=3.1b 2=3.1c (fixed when the board reports it)")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"autostart"       , configuration.autostart       , 0      ,1      ,0      ,NULL                        ,"Autostart")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"min_fb_current"  , configuration.min_fb_current  , 0      ,255    ,0      ,callback_ConfigFunction     ,"Current at which to switch to feedback")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"min_music_pw"    , configuration.min_music_pw    , 0      ,1000   ,0      ,NULL                        ,"Shortest pulse of a sounding MIDI/SID note [uSec], at most max_tr_pw, 0=off")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"midi_volumescale", configuration.midi_volumescale, 100    ,200    ,0      ,NULL                        ,"Volume of all MIDI notes before their VMS envelope [%], clipped at full volume, 100=unchanged")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"comp_attac"      , configuration.compressor_attac  , 0      ,255    ,0      ,NULL                      ,"Compressor Attac Setting")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"comp_sustain"    , configuration.compressor_sustain  , 0      ,255    ,0      ,NULL                    ,"Compressor Sustain Setting")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"comp_release"    , configuration.compressor_release  , 0      ,255    ,0      ,NULL                    ,"Compressor Release Setting")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"comp_dutyOffset" , configuration.compressor_maxDutyOffset  , 0      ,255    ,0      ,NULL              ,"Maximum Dutycycle offset before hard limit")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"comp_on"         , configuration.compressor_on   , 0      ,1      ,0      ,NULL                        ,"Duty compressor 1=on 0=off (no compression, the comp_ settings are kept; comp_attac 0 is off too)")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"porta_max"       , configuration.porta_max       , 1      ,2000   ,0      ,NULL                        ,"Glide time at MIDI CC 5 = 127 (portamento), ms")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"porta_mode"      , configuration.porta_mode      , 0      ,1      ,0      ,NULL                        ,"Portamento: 0 = every note glides, 1 = only notes that follow the previous one within the glide time")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"stereo_pos"      , configuration.stereo_position , 0      ,127    ,0      ,callback_stereo             ,"Stereo position 0=left 64=centre 127=right")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"stereo_width"    , configuration.stereo_width    , 0      ,127    ,0      ,callback_stereo             ,"Pan steps around the position at full volume")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"stereo_slope"    , configuration.stereo_slope    , 1      ,127    ,0      ,callback_stereo             ,"Volume drop per pan step outside the width [of 127]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"grid_fuse"       , configuration.grid_fuse       , 0      ,200    ,0      ,callback_GridFunction       ,"Breaker/fuse rating per phase [A], 0=limiter off")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"grid_breaker"    , configuration.grid_breaker    , 0      ,4      ,0      ,callback_GridFunction       ,"Breaker type 0=A 1=B 2=C 3=D (IEC 60898) 4=US (UL 489)")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"grid_supply"     , configuration.grid_supply     , 0      ,2      ,0      ,callback_GridFunction       ,"Supply 0=single phase 1=single phase doubler 2=three phase")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"grid_form"       , configuration.grid_form       , 0      ,250    ,100    ,callback_GridFunction       ,"Line current form factor vs sine, 0=typical for supply")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"grid_margin"     , configuration.grid_margin     , 10     ,100    ,0      ,callback_GridFunction       ,"Continuous limit [% of breaker rating]")
    ADD_PARAM(PARAM_CONFIG  ,pdTRUE ,"prim_rms_tau"    , configuration.prim_rms_tau    , 1      ,600    ,10     ,NULL                        ,"Primary RMS current averaging time [s]")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g0"         , configuration.telemetry_gauge[0], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 0 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g1"         , configuration.telemetry_gauge[1], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 1 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g2"         , configuration.telemetry_gauge[2], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 2 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g3"         , configuration.telemetry_gauge[3], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 3 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g4"         , configuration.telemetry_gauge[4], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 4 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g5"         , configuration.telemetry_gauge[5], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 5 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_g6"         , configuration.telemetry_gauge[6], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry gauge 6 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_c0"         , configuration.telemetry_chart[0], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry chart 0 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_c1"         , configuration.telemetry_chart[1], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry chart 1 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_c2"         , configuration.telemetry_chart[2], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry chart 2 assignment (0=none)")
    ADD_PARAM(PARAM_CONFIG  ,pdFALSE,"tele_c3"         , configuration.telemetry_chart[3], 0      ,N_TELE ,0      ,NULL                        ,"Telemetry chart 3 assignment (0=none)")
};

uint8_t get_conf_size(void) {
	return PARAM_SIZE(confparam);
}

/**
 * @brief Writes the dataset again when the load found config parameters it didn't have (added by a firmware update)
 *
 * They keep their defaults; afterwards the EEPROM holds the stored values plus them, so the next start finds
 * everything. Not when the dataset had errors (those stay a fault until "eeprom save"). One info alarm names them.
 * @param handle Terminal handle for output messages
 */
static void eeprom_add_missing(TERMINAL_HANDLE * handle){
    const uint8_t * missing;
    uint8_t count = EEPROM_missing_params(&missing);
    if(count == 0 || EEPROM_not_valid()) return;

    EEPROM_1_UpdateTemperature();
    EEPROM_write_conf(confparam, PARAM_SIZE(confparam), 0, handle);

    //"EEPROM updated: added porta_max = 300 (default), stereo_pos = 64 (default)"
    char message[160];
    char value[96];
    uint32_t len = snprintf(message, sizeof(message), "EEPROM updated: added");
    for(uint8_t i = 0; i < count; i++){
        //"name;value;type;size;min;max" -> "name = value"
        print_param_buffer(value, confparam, missing[i]);
        char * sep = strchr(value, ';');
        if(sep == NULL) continue;
        *sep = '\0';
        char * end = strchr(sep + 1, ';');
        if(end != NULL) *end = '\0';
        int32_t n = snprintf(message + len, sizeof(message) - len, "%s %s = %s (default)", i ? "," : "", value, sep + 1);
        if(n < 0 || len + n >= sizeof(message) - 16){
            snprintf(message + len, sizeof(message) - len, " and %u more", (unsigned)(count - i));
            len = strlen(message);
            break;
        }
        len += n;
    }
    ttprintf("%s\r\n", message);
    alarm_push_c(ALM_PRIO_INFO, message, strlen(message), ALM_NO_VALUE);
}

/**
 * @brief Load configuration from EEPROM and apply all settings
 * @param handle Terminal handle for output messages
 */
void eeprom_load(TERMINAL_HANDLE * handle){
    EEPROM_read_conf(confparam, PARAM_SIZE(confparam) ,0,handle);
    hw_rev_apply_board(pdTRUE);
    eeprom_add_missing(handle);
    if(param.offtime<3) param.offtime=3;
    update_ivo();
    update_visibilty();
    uart_baudrate(configuration.baudrate);
    ramp.changed = pdTRUE;
    qcw_regenerate_ramp();
    init_telemetry();
    telemetry_layout_apply();
    callback_temp_pid(confparam,0,handle);
    callback_ext_interrupter(confparam,0,handle);
    callback_ConfigFunction(confparam,0,handle);
}



/**
 * @brief Update parameter visibility based on configuration
 *
 * Hides/shows CT2 parameters based on ct2_type (current vs voltage mode).
 * Also controls vdrive visibility based on hardware revision.
 */
void update_visibilty(void){

    switch(configuration.ct2_type){
        case CT2_TYPE_CURRENT:
            set_visibility(confparam,CONF_SIZE, "ct2_current",pdFALSE);
            set_visibility(confparam,CONF_SIZE, "ct2_voltage",pdFALSE);
            set_visibility(confparam,CONF_SIZE, "ct2_offset",pdFALSE);
            set_visibility(confparam,CONF_SIZE, "ct2_ratio",pdTRUE);
            set_visibility(confparam,CONF_SIZE, "ct2_burden",pdTRUE);
        break;
        case CT2_TYPE_VOLTAGE:
            set_visibility(confparam,CONF_SIZE, "ct2_ratio",pdFALSE);
            set_visibility(confparam,CONF_SIZE, "ct2_burden",pdFALSE);
            set_visibility(confparam,CONF_SIZE, "ct2_current",pdTRUE);
            set_visibility(confparam,CONF_SIZE, "ct2_voltage",pdTRUE);
            set_visibility(confparam,CONF_SIZE, "ct2_offset",pdTRUE);
        break;
    }
    
    set_visibility(confparam, CONF_SIZE, "vdrive", configuration.hw_rev > 0 ? pdTRUE : pdFALSE);   
    //fixed by the board: not offered as a setting (the "hwrev" command and the hw_rev feature still show it)
    set_visibility(confparam, CONF_SIZE, "hw_rev", hw_rev_locked() ? pdFALSE : pdTRUE);

}

// clang-format on

/**
 * @brief Initialize Teslaterm interface if terminal mode supports it
 * @param handle Terminal handle to check and initialize
 */
void init_tt_if_enabled(TERMINAL_HANDLE* handle) {
    if (portM->term_mode!=PORT_TERM_VT100) {
        uint8_t include_chart;
        if (portM->term_mode==PORT_TERM_TT) {
            include_chart = pdTRUE;
        } else {
            include_chart = pdFALSE;
        }
        init_tt(include_chart,handle);
    }
}

/**
 * @brief Update IVO (invert option) hardware control register
 *
 * Applies ivo_uart and ivo_led configuration to IVO_Control hardware register.
 */
void update_ivo(){
    switch(configuration.ivo_uart){
    case UART_IVO_NONE:
        clear_bit(IVO_Control, IVO_UART_TX_BIT);
        clear_bit(IVO_Control, IVO_UART_RX_BIT);
        break;
    case UART_IVO_TX:
        set_bit(IVO_Control, IVO_UART_TX_BIT);
        clear_bit(IVO_Control, IVO_UART_RX_BIT);
        break;
    case UART_IVO_RX:
        set_bit(IVO_Control, IVO_UART_RX_BIT);
        clear_bit(IVO_Control, IVO_UART_TX_BIT);
        break;
    case UART_IVO_RX_TX:
        set_bit(IVO_Control, IVO_UART_RX_BIT);
        set_bit(IVO_Control, IVO_UART_TX_BIT);
        break;
    }  
    if(configuration.ivo_led){
        set_bit(IVO_Control, IVO_LED_BIT);
    }else{
        clear_bit(IVO_Control, IVO_LED_BIT);
    }
    
}

/**
 * @brief Callback when UART inversion parameter changes
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle for error messages
 * @return pdTRUE if valid value, pdFALSE otherwise
 */
uint8_t callback_ivoUART(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    if(configuration.ivo_uart == UART_IVO_NONE || configuration.ivo_uart == UART_IVO_TX || configuration.ivo_uart == UART_IVO_RX || configuration.ivo_uart == UART_IVO_RX_TX){
        update_ivo();   
        return 1;
    }else{
        ttprintf("Only the folowing combinations are allowed\r\n");
        ttprintf("0  = no inversion\r\n");
        ttprintf("1  = rx inverted, tx not inverted\r\n");
        ttprintf("10 = rx not inverted, tx inverted\r\n");
        ttprintf("11 = rx and tx inverted\r\n");
        return 0;
    }
}

/**
 * @brief Callback when LED inversion parameter changes
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle
 * @return pdTRUE always
 */
uint8_t callback_ivoLED(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    update_ivo();
    return 1;
}


/**
 * @brief Callback when visibility-affecting parameter changes
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle
 * @return pdTRUE always
 */
uint8_t callback_VisibleFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    update_visibilty();
    return 1;
}


/**
 * @brief Callback when maximum current parameters change
 *
 * Validates max currents against CT1 measurement range. Halts operation,
 * reconfigures ZCD to PWM, and updates Teslaterm.
 *
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle for warnings
 * @return pdTRUE always
 */
uint8_t callback_TTupdateFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle) {
    
    uint32_t max_current_cmp = ((4080ul * configuration.ct1_ratio) / configuration.ct1_burden)/100; //Amperes
    uint32_t max_current_meas = ((5000ul * configuration.ct1_ratio) / configuration.ct1_burden)/100; //Amperes
    
    if(configuration.max_tr_current>max_current_cmp || configuration.max_qcw_current>max_current_cmp){
        ttprintf("Warning: Max CT1 current with the current setup is %uA for OCD and %uA for peak measurement\r\n",max_current_cmp,max_current_meas);
        if(configuration.max_tr_current>max_current_cmp) configuration.max_tr_current = max_current_cmp;
        if(configuration.max_qcw_current>max_current_cmp) configuration.max_qcw_current = max_current_cmp;
    }
    //the soft start level can't be above the maximum current
    if(configuration.softstart_current > configuration.max_tr_current){
        ttprintf("Warning: softstart_current is limited to max_tr_current (%uA)\r\n", configuration.max_tr_current);
        configuration.softstart_current = configuration.max_tr_current;
    }
    uint8 sfflag = system_fault_Read();
    
    sysflt_set(pdTRUE); //halt tesla coil operation during updates!
    
    configure_ZCD_to_PWM();
    //external interrupter: its compare 2 (soft start on or off) is only written by interrupter_update_ext()
    if(configuration.ext_interrupter) interrupter_update_ext();

    system_fault_Control = sfflag;

    recalc_telemetry_limits();

    init_tt_if_enabled(handle);
	return 1;
}

/**
 * @brief Callback when autotune parameters change
 *
 * Validates that tune_start < tune_end.
 *
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle for error messages
 * @return pdTRUE always
 */
uint8_t callback_TuneFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle) {
    if(param.tune_start >= param.tune_end){
        ttprintf("ERROR: tune_start > tune_end\r\n");
		return 1;
	} else
		return 1;
}



/**
 * @brief Set UART baudrate by calculating optimal clock divider
 *
 * Calculates clock divider that produces baudrate closest to requested value.
 * Updates UART hardware and Teslaterm datarate limits.
 *
 * @param baudrate Desired baudrate in bits per second
 */
void uart_baudrate(uint32_t baudrate){
    float divider = (float)(BCLK__BUS_CLK__HZ/8)/(float)baudrate;
    uint16_t divider_selected=1;
    
    uint32_t down_rate = (BCLK__BUS_CLK__HZ/8)/floor(divider);
    uint32_t up_rate = (BCLK__BUS_CLK__HZ/8)/ceil(divider);
   
    float down_rate_error = (down_rate/(float)baudrate)-1;
    float up_rate_error = (up_rate/(float)baudrate)-1;
    
    UART_Stop();
    if(fabs(down_rate_error) < fabs(up_rate_error)){
        //selected round down divider
        divider_selected = floor(divider);
    }else{
        //selected round up divider
        divider_selected = ceil(divider);
    }

    UART_CLK_SetDividerValue(divider_selected);
    
    tt.n.rx_datarate.max = baudrate / 8;
    tt.n.tx_datarate.max = baudrate / 8;
    
    UART_Start();  
    
}

/**
 * @brief Callback when baudrate parameter changes
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle
 * @return pdTRUE always
 */
uint8_t callback_baudrateFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    uart_baudrate(configuration.baudrate);
 
    return 1;
}


/**
 * @brief Callback for configuration parameter changes
 *
 * Halts Tesla coil, reconfigures hardware (watchdog, interrupter, charging,
 * ZCD to PWM, telemetry), updates visibility, and reinitializes Teslaterm.
 *
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle
 * @return pdTRUE always
 */
uint8_t callback_ConfigFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    uint8 sfflag = system_fault_Read();
    uint8 interlock_before = sysfault.interlock;
    sysflt_set(pdTRUE); //halt tesla coil operation during updates!
    
    if(configuration.hw_rev > 0){
        dcdc_ena_Write(0); //disable DCDC
        digipot_set_voltage(configuration.vdrive);
    }
    
    WD_enable(configuration.watchdog);
    configure_interrupter();
	initialize_charging();
	configure_ZCD_to_PWM();
    update_visibilty();
    reconfig_charge_timer();
    
    recalc_telemetry_limits();

    init_tt_if_enabled(handle);
    
    if(configuration.hw_rev > 0){
        dcdc_ena_Write(1); //enable DCDC
    }
    tsk_analog_recalc_drive_top(configuration.drive_factor);
    
    if(configuration.is_qcw){
       ramp.changed = pdTRUE;
        qcw_regenerate_ramp();   
    }
    
	sysfault.interlock = interlock_before;
	if(interlock_before){
		sysflt_set(pdFALSE); //keep the hardware fault line asserted
	}else{
		system_fault_Control = sfflag;
	}
    return 1;
}

/**
 * @brief Callback for grid limiter parameters
 *
 * Restarts the limiter so a changed fuse/voltage does not retain a stale
 * trip or current scale. A "grid_form" below 1.00 is raised to 1.00 (0 = typical).
 */
uint8_t callback_GridFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    //Below 1.00 the line current would be less than a sine's: not possible, so it means "typical"
    if(configuration.grid_form != 0 && configuration.grid_form < 100){
        configuration.grid_form = 100;
    }
    grid_regulator_reset();
    return 1;
}

/**
 * @brief Default callback (no action)
 * @param params Parameter array
 * @param index Index of changed parameter
 * @param handle Terminal handle
 * @return pdTRUE always
 */
uint8_t callback_DefaultFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    
    return 1;
}


/**
 * @brief Display connected client information
 * @param handle Terminal handle for output
 */
void con_info(TERMINAL_HANDLE * handle){
    #define COL_A 9
    #define COL_B 15
    ttprintf("\r\nConnected clients:\r\n");
    TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_A);
    ttprintf("Num");
    TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
    ttprintf("| Remote IP\r\n");
    
    for(uint8_t i=0;i<NUM_MIN_CON;i++){
        if(socket_info[i].socket==SOCKET_CONNECTED){
            TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_A);
            ttprintf("\033[36m%d", i);
            TERM_sendVT100Code(handle, _VT100_CURSOR_SET_COLUMN, COL_B);
            ttprintf("\033[32m%s\r\n", socket_info[i].info);
        }
    }
    TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
}

/**
 * @brief Display number of connected clients
 * @param handle Terminal handle for output
 */
void con_numcon(TERMINAL_HANDLE * handle){
    uint8_t cnt=0;
    for(uint8_t i=0;i<NUM_MIN_CON;i++){
        if(socket_info[i].socket==SOCKET_CONNECTED){
            cnt++;
        }
    }
    ttprintf("CLI-Sessions: %u/%u\r\n",cnt ,NUM_MIN_CON);
}

/**
 * @brief Interactive MIN protocol statistics monitor
 *
 * Displays real-time MIN protocol statistics. Press CTRL+C to exit, 'r' to reset stats.
 *
 * @param handle Terminal handle for I/O
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t con_minstat(TERMINAL_HANDLE * handle){
    TERM_sendVT100Code(handle, _VT100_CLS,0);
    TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE,0);
  
    while(true){

        uint8_t c = getch(handle, 200 /portTICK_RATE_MS);
        if(c == CTRL_C || c == 'q'){  //0x03 = CTRL+C
            break;   
        }else if ( c == 'r'){
            min_ctx.transport_fifo.dropped_frames = 0;
            min_ctx.transport_fifo.spurious_acks = 0;
            min_ctx.transport_fifo.resets_received = 0;
            min_ctx.transport_fifo.sequence_mismatch_drop = 0;
            min_ctx.transport_fifo.n_frames_max = 0;
            min_ctx.transport_fifo.crc_fails = 0;
            min_time.resync = 0;
        }
        
        TERM_sendVT100Code(handle, _VT100_CURSOR_POS1,0);
        ttprintf("MIN monitor    (press [CTRL+C] for quit or press [r] for reset stats)\r\n");
        ttprintf("%sDropped frames        : %lu\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0), min_ctx.transport_fifo.dropped_frames);
        ttprintf("%sSpurious acks         : %lu\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_ctx.transport_fifo.spurious_acks);
        ttprintf("%sResets received       : %lu\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_ctx.transport_fifo.resets_received);
        ttprintf("%sSequence mismatch drop: %lu\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_ctx.transport_fifo.sequence_mismatch_drop);
        ttprintf("%sMax frames in buffer  : %u\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_ctx.transport_fifo.n_frames_max);
        ttprintf("%sCRC errors            : %u\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_ctx.transport_fifo.crc_fails);
        ttprintf("%sRemote Time           : %u\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_time.remote);
        ttprintf("%sLocal Time            : %u\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),l_time);
        ttprintf("%sDiff Time             : %i\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_time.diff);
        ttprintf("%sResync count          : %u\r\n", TERM_getVT100Code(_VT100_ERASE_LINE_END, 0),min_time.resync);
    }
    TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE,0);
    return 1; 
}

/**
 * @brief Command: Display connection info and MIN protocol stats
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = "info", "numcon", or "min"
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_con(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("con [info|numcon|min]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }

    if(strcmp(args[0], "info") == 0){
        con_info(handle);
        return TERM_CMD_EXIT_SUCCESS;
    }

    if(strcmp(args[0], "numcon") == 0){
        con_numcon(handle);
        return TERM_CMD_EXIT_SUCCESS;
    }

    if(strcmp(args[0], "min") == 0){
        con_minstat(handle);
        return TERM_CMD_EXIT_SUCCESS;
    }
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Calibrate drive voltage measurement
 *
 * Collects ADC samples and calculates calibration factor based on
 * user-provided measured voltage.
 *
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = measured voltage in volts
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_calib(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    
    #define NUM_CALIB_SAMPLES 16    
    
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("calib [measured voltage]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }

    float voltage = atof(args[0]);
    tsk_analog_recalc_drive_top(1.0f);
    
    ttprintf("Collecting samples for %f drive Voltage ...\r\n", voltage);
    Term_check_break(handle,100);
    
    
    uint32_t i=NUM_CALIB_SAMPLES;
    
    uint32_t accu = 0;
    
    while(i){
        uint32_t sample = read_driver_mv();
        accu += sample;
        ttprintf("Sample %u: %u mv\r\n", i, sample); 
        
        if(Term_check_break(handle,100) == pdFALSE){
            ttprintf("Canceled by user\r\n");
            goto abort;
        }
        i--;
    }
    
    accu = accu / NUM_CALIB_SAMPLES;
    
    configuration.drive_factor =  voltage * 1000.0f / (float)accu;
    
    ttprintf ("New factor: %f\r\n", configuration.drive_factor);
    
    abort:
    
    tsk_analog_recalc_drive_top(configuration.drive_factor);
    
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Send feature list to Teslaterm
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_features(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
	version_update();
	for (uint8_t i = 0; i < sizeof(version)/sizeof(char*); i++) {
       send_features(version[i],handle); 
    }
    return TERM_CMD_EXIT_SUCCESS; 
}

/**
 * @brief Command: Send configuration to Teslaterm
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_config_get(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    char buffer[80];
	for (uint8_t current_parameter = 0; current_parameter < sizeof(confparam) / sizeof(parameter_entry); current_parameter++) {
        if(confparam[current_parameter].parameter_type == PARAM_CONFIG  && confparam[current_parameter].visible){
            print_param_buffer(buffer, confparam, current_parameter);
            send_config(buffer,confparam[current_parameter].help, handle);
        }
    }
    send_config("NULL","NULL", handle);
    return TERM_CMD_EXIT_SUCCESS; 
}

/**
 * @brief Command: Jump to bootloader for firmware update
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_bootloader(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
#if USE_BOOTLOADER
    Bootloadable_Load();
#endif
	return TERM_CMD_EXIT_SUCCESS;
}


/**
 * @brief Command: Kill/unkill interrupter and control bus
 *
 * Subcommands:
 * - set: Emergency stop (kill interrupter, stop MIDI, turn off bus)
 * - reset: Clear killbit and faults
 * - get: Display killbit status
 *
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = "set", "reset", or "get"
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_udkill(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: kill [set|reset|get]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(strcmp(args[0], "set") == 0){
        interrupter_kill();
    	tsk_midi_kill();
    	bus_command = BUS_COMMAND_OFF;
        
        QCW_delete_timer();
        
    	interrupter_kill();
    	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_GREEN);
    	ttprintf("Killbit set\r\n");
        alarm_push(ALM_PRIO_CRITICAL, "FAULT: Killbit set", ALM_NO_VALUE);
    	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
        return TERM_CMD_EXIT_SUCCESS;
    }else if(strcmp(args[0], "reset") == 0){
        interrupter_unkill();
        reset_fault();
        charge_blocked = 0;     //after a charge_timeout trip: the bus may charge again (autostart too)
        grid_regulator_reset();
        WD_sessionEnd(0);       //ends a link pause (watchdog 0): TR and QCW repeat stay off
        interrupter_restoreExt();   //the kill bit switched the external input off
        sysflt_clr(pdTRUE); 
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_GREEN);
    	ttprintf("Killbit reset\r\n");
        alarm_push(ALM_PRIO_INFO, "INFO: Killbit reset", ALM_NO_VALUE);
    	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
        return TERM_CMD_EXIT_SUCCESS;
    }else if(strcmp(args[0], "get") == 0){
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
        ttprintf("Killbit: %u\r\n",sysfault.interlock);
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);;
        return TERM_CMD_EXIT_SUCCESS;
    }
    return TERM_CMD_EXIT_SUCCESS;
}


uint8_t CMD_grid(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    if(argCount && strcmp(args[0], "-?") == 0){
        ttprintf("Usage: grid [reset]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(argCount && strcmp(args[0], "reset") == 0){
        grid_regulator_reset();
        //the fuse fault is only set by the grid limiter's trips (the killbit stays: "kill reset")
        sysfault.fuse = 0;
        ttprintf("Grid limiter reset\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(argCount && strcmp(args[0], "status") != 0){
        ttprintf("Usage: grid [reset]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(configuration.grid_fuse == 0){
        ttprintf("Grid limiter: disabled (grid_fuse=0)\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }

    uint16_t scale = grid_regulator_get_scale();
    const char *state = grid_regulator_is_tripped() ? "TRIPPED" : (scale < 1000 ? "LIMITING" : "OK");
    int32_t grid_i = tt.n.grid_i.value;
    int32_t bus_i = tsk_analog_bus_i_avg_dA();
    uint16_t form = grid_regulator_form_x100();

    ttprintf("Grid limiter: %s\r\n", state);
    ttprintf("Breaker: %s %uA, %s, margin %u%%\r\n", grid_regulator_breaker_name(), configuration.grid_fuse,
             grid_regulator_supply_name(), configuration.grid_margin);
    ttprintf("Form factor: %u.%02u%s\r\n", form / 100, form % 100, configuration.grid_form ? "" : " (typical)");
    ttprintf("Bus current (average): %i.%iA\r\n", bus_i / 10, bus_i % 10);
    ttprintf("Line current per phase: %i.%iA RMS (%i%% of rating)\r\n", grid_i / 10, grid_i % 10,
             (int)(configuration.grid_fuse ? (grid_i * 10) / configuration.grid_fuse : 0));
    ttprintf("Current limit: %u.%u%% of max_tr_current  Breaker heat: %i%% of trip\r\n", scale / 10, scale % 10, tt.n.i2t_i.value);
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Get parameter value(s)
 *
 * No args: prints all visible parameters
 * With parameter name: prints that specific parameter
 *
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = parameter name (optional)
 * @return TERM_CMD_EXIT_SUCCESS or 0 on error
 */
uint8_t CMD_get(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    
    if(argCount==0){
        print_param_help(confparam, PARAM_SIZE(confparam), handle);
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(strcmp(args[0], "-?") == 0){
        ttprintf("Usage: get [parameter]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
	for (uint8_t current_parameter = 0; current_parameter < sizeof(confparam) / sizeof(parameter_entry); current_parameter++) {
		if (strcmp(args[0], confparam[current_parameter].name) == 0) {
			//Parameter found:
			print_param(confparam,current_parameter,handle);
			return TERM_CMD_EXIT_SUCCESS;
		}
	}
	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
	ttprintf("E: unknown param\r\n");
	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
	return 0;
}

/**
 * @brief Command: Set parameter to new value
 *
 * Finds parameter by name, validates value, calls callback if present.
 *
 * @param handle Terminal handle
 * @param argCount Number of arguments (must be >= 2)
 * @param args args[0] = parameter name, args[1] = value
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_set(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {

	if(argCount<2){
        ttprintf("Usage: set [parameter] [value]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
  
	for (uint8_t current_parameter = 0; current_parameter < sizeof(confparam) / sizeof(parameter_entry); current_parameter++) {
		if (strcmp(args[0], confparam[current_parameter].name) == 0) {
			//parameter name found:

			if (cli_param_refused(&confparam[current_parameter], handle)) return TERM_CMD_EXIT_SUCCESS;

			if (updateDefaultFunction(confparam, args[1],current_parameter, handle)){
                if(confparam[current_parameter].callback_function){
                    if (confparam[current_parameter].callback_function(confparam, current_parameter, handle)){
                        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_GREEN);
                        ttprintf("OK\r\n");
                        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
                        return TERM_CMD_EXIT_SUCCESS;
                    }else{
                        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
                        ttprintf("ERROR: Callback\r\n");
                        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
                        return TERM_CMD_EXIT_SUCCESS;
                    }
                }else{
                    TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_GREEN);
                    ttprintf("OK\r\n");
                    TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
                    return TERM_CMD_EXIT_SUCCESS;
                }
			} else {
				TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
				ttprintf("NOK\r\n");
				TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
				return TERM_CMD_EXIT_SUCCESS;
			}
		}
	}
	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
	ttprintf("E: unknown param\r\n");
	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
	return TERM_CMD_EXIT_SUCCESS;
}


/**
 * @brief Command: Save or load EEPROM configuration
 *
 * Subcommands:
 * - save: Write current configuration to EEPROM
 * - load: Read configuration from EEPROM and apply
 *
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = "save" or "load"
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_eeprom(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: eeprom [load|save|check]\r\n");
        ttprintf("  load  - Load configuration from EEPROM\r\n");
        ttprintf("  save  - Save configuration to EEPROM\r\n");
        ttprintf("  check - Check EEPROM content with debug output\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    EEPROM_1_UpdateTemperature();
	uint8 sfflag = system_fault_Read();
	sysflt_set(pdTRUE); //halt tesla coil operation during updates!
    
	if(strcmp(args[0], "save") == 0){
        EEPROM_check_hash(confparam,PARAM_SIZE(confparam),handle);
	    EEPROM_write_conf(confparam, PARAM_SIZE(confparam),0, handle);
        
	}else if(strcmp(args[0], "load") == 0){
		EEPROM_read_conf(confparam, PARAM_SIZE(confparam) ,0,handle);
        hw_rev_apply_board(pdFALSE);
        eeprom_add_missing(handle);
        telemetry_layout_apply();
        
        configure_interrupter();
	    initialize_charging();
	    configure_ZCD_to_PWM();
	}else if(strcmp(args[0], "check") == 0){
		// EEPROM content check with extensive debug output
		uint16_t addr = 0;
		uint8_t data[DATASET_BYTES];
		uint32_t temp_hash = 0;
		uint16_t param_num = 0;
		uint16_t total_bytes = 0;
		
		ttprintf("\r\n=== EEPROM Content Check ===\r\n");
		ttprintf("EEPROM Size: %u bytes\r\n", CY_EEPROM_SIZE);
		ttprintf("Row Size: %u bytes\r\n", CY_EEPROM_SIZEOF_ROW);
		ttprintf("Total Rows: %u\r\n\r\n", CY_EEPROM_SIZE / CY_EEPROM_SIZEOF_ROW);
		
		// Read and validate header
		ttprintf("--- Header Check ---\r\n");
		ttprintf("Address 0x%04X: ", addr);
		for(int i = 0; i < DATASET_BYTES; i++){
			data[i] = EEPROM_READ_BYTE(addr);
			ttprintf("0x%02X ", data[i]);
			addr++;
		}
		ttprintf("\r\n");
		
		if(data[0] == 0x00 && data[1] == 0xC0 && data[2] == 0xFF && data[3] == 0xEE){
			ttprintf("Header VALID (0x00 0xC0 0xFF 0xEE)\r\n\r\n");
		}else{
			ttprintf("Header INVALID! Expected: 0x00 0xC0 0xFF 0xEE\r\n");
			ttprintf("No valid dataset found in EEPROM\r\n\r\n");
			system_fault_Control = sfflag;
			return TERM_CMD_EXIT_SUCCESS;
		}
		
		total_bytes = addr;
		
		// Parse parameter entries
		ttprintf("--- Parameter Entries ---\r\n");
		while(addr < CY_EEPROM_SIZE){
			// Read parameter header (4 bytes hash + 1 byte size)
			for(int i = 0; i < DATASET_BYTES; i++){
				data[i] = EEPROM_READ_BYTE(addr);
				addr++;
			}
			
			// Check for trailer
			if(data[0] == 0xDE && data[1] == 0xAD && data[2] == 0xBE && data[3] == 0xEF){
				ttprintf("\r\n--- Trailer Found ---\r\n");
				ttprintf("Address 0x%04X: 0x%02X 0x%02X 0x%02X 0x%02X (DEADBEEF)\r\n", 
						addr - DATASET_BYTES, data[0], data[1], data[2], data[3]);
				total_bytes = addr;
				break;
			}
			
			// Reconstruct hash
			temp_hash = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);
			uint8_t param_size = data[4];
			
			param_num++;
			ttprintf("\r\nParam #%u @ 0x%04X:\r\n", param_num, addr - DATASET_BYTES);
			ttprintf("  Hash: 0x%08lX ", temp_hash);
			
			// Try to find matching parameter
			uint8_t found = 0;
			for(uint8_t i = 0; i < PARAM_SIZE(confparam); i++){
				if(confparam[i].parameter_type == PARAM_CONFIG){
					uint32_t calc_hash = djb_hash(confparam[i].name);
					if(calc_hash == temp_hash){
						ttprintf("[%s]\r\n", confparam[i].name);
						found = 1;
						
						// Check size match
						if(confparam[i].size != param_size){
							ttprintf("  SIZE MISMATCH! EEPROM: %u, Code: %u\r\n", 
									param_size, confparam[i].size);
						}else{
							ttprintf("  Size: %u bytes (OK)\r\n", param_size);
						}
						
						// Display data value
						ttprintf("  Data: ");
						for(uint8_t j = 0; j < param_size; j++){
							uint8_t byte_val = EEPROM_READ_BYTE(addr);
							ttprintf("0x%02X ", byte_val);
							addr++;
						}
						ttprintf("\r\n");
						
						// Display interpreted value
						addr -= param_size; // Go back to read value
						switch(confparam[i].type){
							case TYPE_UNSIGNED:
								if(param_size == 1){
									uint8_t val = EEPROM_READ_BYTE(addr);
									if(confparam[i].div){
										ttprintf("  Value: %u.%u\r\n", val / confparam[i].div, val % confparam[i].div);
									}else{
										ttprintf("  Value: %u\r\n", val);
									}
								}else if(param_size == 2){
									uint16_t val = EEPROM_READ_BYTE(addr) | (EEPROM_READ_BYTE(addr + 1) << 8);
									if(confparam[i].div){
										ttprintf("  Value: %u.%u\r\n", val / confparam[i].div, val % confparam[i].div);
									}else{
										ttprintf("  Value: %u\r\n", val);
									}
								}else if(param_size == 4){
									uint32_t val = EEPROM_READ_BYTE(addr) | (EEPROM_READ_BYTE(addr + 1) << 8) | 
												   (EEPROM_READ_BYTE(addr + 2) << 16) | (EEPROM_READ_BYTE(addr + 3) << 24);
									if(confparam[i].div){
										ttprintf("  Value: %lu.%lu\r\n", val / confparam[i].div, val % confparam[i].div);
									}else{
										ttprintf("  Value: %lu\r\n", val);
									}
								}
								break;
							case TYPE_SIGNED:
								if(param_size == 1){
									int8_t val = (int8_t)EEPROM_READ_BYTE(addr);
									if(confparam[i].div){
										ttprintf("  Value: %d.%d\r\n", val / confparam[i].div, abs(val % confparam[i].div));
									}else{
										ttprintf("  Value: %d\r\n", val);
									}
								}else if(param_size == 2){
									int16_t val = (int16_t)(EEPROM_READ_BYTE(addr) | (EEPROM_READ_BYTE(addr + 1) << 8));
									if(confparam[i].div){
										ttprintf("  Value: %d.%d\r\n", val / confparam[i].div, abs(val % confparam[i].div));
									}else{
										ttprintf("  Value: %d\r\n", val);
									}
								}else if(param_size == 4){
									int32_t val = (int32_t)(EEPROM_READ_BYTE(addr) | (EEPROM_READ_BYTE(addr + 1) << 8) | 
															(EEPROM_READ_BYTE(addr + 2) << 16) | (EEPROM_READ_BYTE(addr + 3) << 24));
									if(confparam[i].div){
										ttprintf("  Value: %ld.%ld\r\n", val / confparam[i].div, abs(val % confparam[i].div));
									}else{
										ttprintf("  Value: %ld\r\n", val);
									}
								}
								break;
							case TYPE_FLOAT:
								if(param_size == 4){
									uint32_t raw = EEPROM_READ_BYTE(addr) | (EEPROM_READ_BYTE(addr + 1) << 8) | 
												   (EEPROM_READ_BYTE(addr + 2) << 16) | (EEPROM_READ_BYTE(addr + 3) << 24);
									float *fptr = (float*)&raw;
									ttprintf("  Value: %f\r\n", *fptr);
								}
								break;
							default:
								ttprintf("  Type: %u\r\n", confparam[i].type);
								break;
						}
						addr += param_size; // Move forward
						break;
					}
				}
			}
			
			if(!found){
				ttprintf("[UNKNOWN - not in current config]\r\n");
				ttprintf("  Size: %u bytes\r\n", param_size);
				ttprintf("  Data: ");
				for(uint8_t j = 0; j < param_size; j++){
					uint8_t byte_val = EEPROM_READ_BYTE(addr);
					ttprintf("0x%02X ", byte_val);
					addr++;
				}
				ttprintf("\r\n");
			}
			
			total_bytes += DATASET_BYTES + param_size;
		}
		
		// Summary
		ttprintf("\r\n=== Summary ===\r\n");
		ttprintf("Total parameters found: %u\r\n", param_num);
		ttprintf("Total bytes used: %u / %u (%.1f%%)\r\n", 
				total_bytes, CY_EEPROM_SIZE, (float)total_bytes * 100.0f / (float)CY_EEPROM_SIZE);
		ttprintf("Free space: %u bytes\r\n", CY_EEPROM_SIZE - total_bytes);
		
		// Check for missing parameters in EEPROM
		ttprintf("\r\n--- Checking for missing parameters ---\r\n");
		uint16_t config_param_count = 0;
		uint16_t missing_count = 0;
		for(uint8_t i = 0; i < PARAM_SIZE(confparam); i++){
			if(confparam[i].parameter_type == PARAM_CONFIG){
				config_param_count++;
				uint32_t calc_hash = djb_hash(confparam[i].name);
				uint8_t found_in_eeprom = 0;
				
				// Search EEPROM for this parameter
				addr = DATASET_BYTES; // Skip header
				while(addr < CY_EEPROM_SIZE){
					for(int j = 0; j < DATASET_BYTES; j++){
						data[j] = EEPROM_READ_BYTE(addr);
						addr++;
					}
					
					if(data[0] == 0xDE && data[1] == 0xAD && data[2] == 0xBE && data[3] == 0xEF){
						break;
					}
					
					temp_hash = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);
					if(temp_hash == calc_hash){
						found_in_eeprom = 1;
						break;
					}
					addr += data[4]; // Skip parameter data
				}
				
				if(!found_in_eeprom){
					ttprintf("  MISSING: [%s] (hash: 0x%08lX)\r\n", confparam[i].name, calc_hash);
					missing_count++;
				}
			}
		}
		
		ttprintf("\r\nConfig parameters in code: %u\r\n", config_param_count);
		if(missing_count > 0){
			ttprintf("Missing from EEPROM: %u\r\n", missing_count);
			ttprintf("\r\nWARNING: EEPROM dataset incomplete!\r\n");
			ttprintf("Run 'eeprom save' to update EEPROM with current configuration.\r\n");
		}else{
			ttprintf("All config parameters found in EEPROM.\r\n");
		}
		
		ttprintf("\r\n=== Check Complete ===\r\n");
	}
    
    system_fault_Control = sfflag;
	return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Control bus power
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = "on" or "off"
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_bus(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: bus [on|off]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }

	if(strcmp(args[0], "on") == 0){
		bus_command = BUS_COMMAND_ON;
		ttprintf("BUS ON\r\n");
        return TERM_CMD_EXIT_SUCCESS;
	}
	if(strcmp(args[0], "off") == 0){
		bus_command = BUS_COMMAND_OFF;
		ttprintf("BUS OFF\r\n");
        return TERM_CMD_EXIT_SUCCESS;
	}
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Load default parameters
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_load_defaults(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    ttprintf("Default parameters loaded\r\n");
    init_config();
    init_telemetry();
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Software reset the controller
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_reset(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    CySoftwareReset();
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Control user relay 3 or 4
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = relay number (3/4), args[1] = state (0/1)
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_relay(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    if(argCount<2 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: relay 3/4 [1|0]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    uint8_t r_number = atoi(args[0]);
    uint8_t value = atoi(args[1]);
    if(value > 1){
        ttprintf("Usage: relay 3/4 [1|0]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(r_number == 3){
        temp_pwm_WriteCompare1(value ? 255 : 0);
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(r_number == 4){
        temp_pwm_WriteCompare2(value ? 255 : 0);
        return TERM_CMD_EXIT_SUCCESS;
    }
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Command: Set PWM duty for user relay 3 or 4
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args args[0] = PWM number (3/4), args[1] = duty (0-255)
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_pwm(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    if(argCount<2 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: pwm 3/4 [0-255]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    uint8_t pwm_number = atoi(args[0]);
    uint8_t value = atoi(args[1]);
    if(value > 255){
        value = 255;
    }
    
    if(pwm_number == 3){
        temp_pwm_WriteCompare1(value);
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(pwm_number == 4){
        temp_pwm_WriteCompare2(value);
        return TERM_CMD_EXIT_SUCCESS;
    }
    return TERM_CMD_EXIT_SUCCESS;
}


/**
 * @brief Command: Read and display hardware revision
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
uint8_t CMD_hwrev(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    ttprintf("Hardware revision is set to: %u = %s\r\n", configuration.hw_rev, SYS_get_rev_string(configuration.hw_rev));
    
    uint8_t rev = SYS_detect_hw_rev();
    
    ttprintf("Hardware revision bits: %u = %s\r\n", rev, SYS_get_rev_string(rev));
    if(hw_rev_locked()){
        ttprintf("Reported by the board: hw_rev is fixed to it\r\n");
    }else if(rev){
        ttprintf("Not a revision this firmware knows: hw_rev is used as set\r\n");
    }else{
        ttprintf("The board reports no revision: hw_rev is used as set\r\n");
    }
    

    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Display signal state with color and newline
 *
 * Displays signal as colored text (red=true, green=false) with newline.
 *
 * @param signal Signal value (0 or 1)
 * @param inverted If true, invert signal before display
 * @param handle Terminal handle for output
 */
void send_signal_state_new(uint8_t signal, uint8_t inverted, TERMINAL_HANDLE * handle){
    if(inverted) signal = !signal; 
    if(signal){
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
        ttprintf("[####] ON \r\n");
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE); 
    }else{
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_GREEN);
        ttprintf("[....] OFF\r\n");
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
    }
}

/**
 * @brief Display signal state with color without newline
 * @param signal Signal value (0 or 1)
 * @param inverted If true, invert signal before display
 * @param handle Terminal handle for output
 */
void send_signal_state_wo_new(uint8_t signal, uint8_t inverted, TERMINAL_HANDLE * handle){
    if(inverted) signal = !signal; 
    if(signal){
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_RED);
        ttprintf("[####] ON ");
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
    }else{
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_GREEN);
        ttprintf("[....] OFF");
        TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
    }
}

/**
 * @brief Command: Display real-time signal states and diagnostics
 *
 * Interactive monitor showing system signals, faults, temperatures, voltages, relays,
 * and bus status. Press CTRL+C to exit.
 *
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Argument array
 * @return TERM_CMD_EXIT_SUCCESS
 */
typedef struct {
	uint8_t category;
} signal_mon_state_t;

#define SIGNAL_MON_CAT_INPUTS   0
#define SIGNAL_MON_CAT_FAULTS   1
#define SIGNAL_MON_CAT_OUTPUTS  2
#define SIGNAL_MON_CAT_ANALOG   3
#define SIGNAL_MON_CAT_COUNT    4

static const char *signal_monitor_category_name(uint8_t category) {
	switch (category) {
		case SIGNAL_MON_CAT_INPUTS:  return "Inputs";
		case SIGNAL_MON_CAT_FAULTS:  return "Faults";
		case SIGNAL_MON_CAT_OUTPUTS: return "Outputs";
		case SIGNAL_MON_CAT_ANALOG:  return "Analog";
		default:                     return "?";
	}
}

static void signal_monitor_print_menu(TERMINAL_HANDLE *handle, uint8_t selected) {
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("| SIGNAL MONITOR                         [q] quit  [TAB] next category    |\r\n");
	ttprintf("| View: ");
	for (uint8_t i = 0; i < SIGNAL_MON_CAT_COUNT; i++) {
		if (i == selected) {
			TERM_sendVT100Code(handle, _VT100_BRIGHT, 0);
			TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_CYAN);
			ttprintf("[%s]", signal_monitor_category_name(i));
			TERM_sendVT100Code(handle, _VT100_RESET_ATTRIB, 0);
		} else {
			ttprintf(" %s ", signal_monitor_category_name(i));
		}
		if (i + 1 < SIGNAL_MON_CAT_COUNT) ttprintf(" | ");
	}
	ttprintf("\r\n+--------------------------------------------------------------------------+\r\n");
}

static void signal_monitor_print_inputs(TERMINAL_HANDLE *handle) {
	ttprintf("+-- INPUTS ----------------------------------------------------------------+\r\n");
	ttprintf("| UVLO pin: ");
	send_signal_state_wo_new(UVLO_Read(), pdTRUE, handle);
	ttprintf("| Clock failure: ");
#ifndef SIMULATOR
	send_signal_state_new(!(CY_GET_XTND_REG8((void CYFAR *)CYREG_FASTCLK_XMHZ_CSR) & 0x80u), pdTRUE, handle);
#else
	send_signal_state_new(1, pdTRUE, handle);
#endif
	ttprintf("| Combined fault pin: ");
	send_signal_state_new(system_fault_Read(), pdTRUE, handle);
}

static void signal_monitor_print_faults(TERMINAL_HANDLE *handle) {
	ttprintf("+-- FAULTS ----------------------------------------------------------------+");
	ttprintf("\r\n| Driver undervoltage: ");
	send_signal_state_new(sysfault.uvlo, pdFALSE, handle);
	ttprintf("| Temp 1: ");
	send_signal_state_wo_new(sysfault.temp1, pdFALSE, handle);
	ttprintf("  Temp 2: ");
	send_signal_state_new(sysfault.temp2, pdFALSE, handle);
	ttprintf("| Fuse: ");
	send_signal_state_wo_new(sysfault.fuse, pdFALSE, handle);
	ttprintf("  Charging: ");
	send_signal_state_new(sysfault.charge, pdFALSE, handle);
	ttprintf("| Watchdog: ");
	send_signal_state_wo_new(sysfault.watchdog, pdFALSE, handle);
	ttprintf("  EEPROM: ");
	send_signal_state_new(sysfault.eeprom, pdFALSE, handle);
	ttprintf("| Bus UVLO: ");
	send_signal_state_wo_new(sysfault.bus_uv, pdFALSE, handle);
	ttprintf("  Feedback: ");
	send_signal_state_new(sysfault.feedback, pdFALSE, handle);
	ttprintf("| Interlock: ");
	send_signal_state_wo_new(sysfault.interlock, pdFALSE, handle);
	ttprintf("  Link: ");
	send_signal_state_new(sysfault.link_state, pdFALSE, handle);
	ttprintf("| Feedback errors: %4u\r\n", feedback_error_cnt);
}

static void signal_monitor_print_outputs(TERMINAL_HANDLE *handle) {
	ttprintf("+-- OUTPUTS ---------------------------------------------------------------+\r\n");
	ttprintf("| Relay 1: ");
	send_signal_state_wo_new(relay_read_bus(), pdFALSE, handle);
	ttprintf("| Relay 2: ");
	send_signal_state_wo_new(relay_read_charge_end(), pdFALSE, handle);
	ttprintf("| Relay 3: ");
	send_signal_state_wo_new(Relay3_Read(), pdFALSE, handle);
	ttprintf("| Relay 4: ");
	send_signal_state_new(Relay4_Read(), pdFALSE, handle);
	ttprintf("| Fan: ");
	send_signal_state_new(Fan_Read(), pdFALSE, handle);
	ttprintf("| Bus status: ");
	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_CYAN);
	switch (tt.n.bus_status.value) {
		case BUS_BATT_OV_FLT:
			ttprintf("Overvoltage");
			break;
		case BUS_BATT_UV_FLT:
			ttprintf("Undervoltage");
			break;
		case BUS_CHARGING:
			ttprintf("Charging");
			break;
		case BUS_OFF:
			ttprintf("Off");
			break;
		case BUS_READY:
			ttprintf("Ready");
			break;
		case BUS_TEMP1_FAULT:
			ttprintf("Temperature fault");
			break;
		default:
			ttprintf("Unknown");
			break;
	}
	TERM_sendVT100Code(handle, _VT100_FOREGROUND_COLOR, _VT100_WHITE);
	ttprintf("\r\n");
}

static void signal_monitor_print_analog(TERMINAL_HANDLE *handle) {
	adc_sample_t *print_sample = tsk_analog_get_readable_buffer();
	ttprintf("+-- ANALOG ----------------------------------------------------------------+\r\n");
	ttprintf("| Temp 1: %i.%i*C  Temp 2: %i.%i*C\r\n", tt.n.temp1.value / 10, tt.n.temp1.value % 10, tt.n.temp2.value / 10, tt.n.temp2.value % 10);
	ttprintf("| Vbus: %u mV  Vbatt: %u mV\r\n", ADC_CountsTo_mVolts(print_sample->v_bus), ADC_CountsTo_mVolts(print_sample->v_batt));
	ttprintf("| Ibus: %u mV  Vdriver: %u mV\r\n", ADC_CountsTo_mVolts(print_sample->i_bus), tt.n.driver_v.value);
}

static void signal_monitor_draw(TERMINAL_HANDLE *handle, signal_mon_state_t *state) {
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);
	signal_monitor_print_menu(handle, state->category);

	switch (state->category) {
		case SIGNAL_MON_CAT_INPUTS:
			signal_monitor_print_inputs(handle);
			break;
		case SIGNAL_MON_CAT_FAULTS:
			signal_monitor_print_faults(handle);
			break;
		case SIGNAL_MON_CAT_OUTPUTS:
			signal_monitor_print_outputs(handle);
			break;
		case SIGNAL_MON_CAT_ANALOG:
			signal_monitor_print_analog(handle);
			break;
		default:
			break;
	}

	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static uint8_t signal_monitor_input(TERMINAL_HANDLE *handle, uint16_t c) {
	if (handle->currProgram->inputStream == NULL) return TERM_CMD_EXIT_SUCCESS;
	switch (c) {
		case '\t':
			xStreamBufferSend(handle->currProgram->inputStream, &c, 1, 20);
			return TERM_CMD_EXIT_SUCCESS;
		case 'q':
		case CTRL_C:
			c = CTRL_C;
			xStreamBufferSend(handle->currProgram->inputStream, &c, 1, 20);
			return TERM_CMD_EXIT_SUCCESS;
		default:
			return TERM_CMD_CONTINUE;
	}
}

static void signal_monitor_task(void *pvParameters) {
	TERMINAL_HANDLE *handle = (TERMINAL_HANDLE *)pvParameters;
	signal_mon_state_t *state = (signal_mon_state_t *)handle->currProgram->userData;
	char c = 0;

	TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);

	do {
		signal_monitor_draw(handle, state);
		xStreamBufferReceive(handle->currProgram->inputStream, &c, sizeof(c), pdMS_TO_TICKS(300));
		if (c == '\t') {
			state->category = (state->category + 1) % SIGNAL_MON_CAT_COUNT;
			TERM_sendVT100Code(handle, _VT100_CLS, 0);
			c = 0;
		}
	} while (c != CTRL_C);

	TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);
	vPortFree(state);
	TERM_killProgramm(handle);
}

uint8_t CMD_signals(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
	UNUSED_VARIABLE(argCount);
	UNUSED_VARIABLE(args);

	signal_mon_state_t *state = pvPortMalloc(sizeof(signal_mon_state_t));
	if (state == NULL) {
		ttprintf("Out of memory\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	state->category = SIGNAL_MON_CAT_INPUTS;

	TermProgram *prog = pvPortMalloc(sizeof(TermProgram));
	if (prog == NULL) {
		vPortFree(state);
		ttprintf("Out of memory\r\n");
		return TERM_CMD_EXIT_ERROR;
	}

	prog->inputHandler = signal_monitor_input;
	prog->args = NULL;
	prog->argCount = 0;
	prog->userData = state;

	TERM_sendVT100Code(handle, _VT100_RESET, 0);
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);

	if (xTaskCreate(signal_monitor_task, "signals", 300, handle, tskIDLE_PRIORITY + 1, &prog->task) == pdFALSE) {
		vPortFree(state);
		vPortFree(prog);
		ttprintf("Failed to start monitor\r\n");
		return TERM_CMD_EXIT_ERROR;
	}

	TERM_attachProgramm(handle, prog);
	return TERM_CMD_EXIT_PROC_STARTED;
}

/**
 * @brief Autocomplete handler for parameter names
 *
 * Searches parameter table for names matching the user's prefix.
 * Populates autocomplete buffer with matching visible parameters.
 *
 * @param handle Terminal handle containing autocomplete state
 * @param parameters Parameter pointer (unused)
 * @return Number of matching parameters found
 */
uint8_t complete_parameter_name(TERMINAL_HANDLE * handle, void * parameters) {
    handle->autocompleteBufferLength = 0;
    char* prefix = pvPortMalloc(128);
    if(prefix == NULL) return 0;
    uint8_t prefix_length;
    memset(prefix, 0, 128);
    handle->autocompleteStart = TERM_findLastArg(handle, prefix, &prefix_length);

    uint8_t num_candidates = sizeof(confparam) / sizeof(parameter_entry);
    handle->autocompleteBuffer = pvPortMalloc(num_candidates * sizeof(char*));
    if(handle->autocompleteBuffer == NULL){
        vPortFree(prefix);
        return 0;
    }
    handle->currAutocompleteCount = 0;
    for (uint8_t current_parameter = 0; current_parameter < num_candidates; current_parameter++) {
        if (!confparam[current_parameter].visible) { continue; }
        char* current_name = (char*) confparam[current_parameter].name;
        if(strncmp(prefix, current_name, prefix_length) == 0){
            handle->autocompleteBuffer[handle->autocompleteBufferLength] = current_name;
            ++handle->autocompleteBufferLength;
        }
    }

    vPortFree(prefix);
    return handle->autocompleteBufferLength;
}

/**
 * @brief Stereo parameter callback: the new position, width and slope apply to all channels at once
 */
uint8_t callback_stereo(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    MidiProc_setStereoConfig(configuration.stereo_position, configuration.stereo_width, configuration.stereo_slope);
    return pdPASS;
}
