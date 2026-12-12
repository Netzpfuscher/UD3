/**
 * @file interrupter.c
 * @brief Interrupter control and pulse generation implementation
 *
 * Implements the core pulse timing system for the Tesla coil. Manages DMA-driven
 * PWM updates, transient mode operation, MIDI/SID synthesis integration, burst
 * timing, and external interrupter input. Coordinates with signal generator and
 * duty compressor for automated modulation.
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

#include "interrupter.h"
#include "hardware.h"
#include "ZCDtoPWM.h"
#include "autotune.h"
#include "SignalGenerator.h"
#include "DutyCompressor.h"
#include "cli_common.h"
#include "qcw.h"
#include "tasks/tsk_fault.h"
#include "tasks/tsk_midi.h"
#include "VMSWrapper.h"
#include "SidProcessor.h"
#include "MidiProcessor.h"
#include "NoteMapper.h"

#ifdef SIMULATOR
#include "sim_hw.h"
#endif

#include <device.h>
#include <math.h>
#include <stdlib.h>

interrupter_params interrupter;

static uint32_t interrupter_calcTimer(uint32_t pw_us, uint32_t offtime_us, uint16_t *period, uint16_t *compare);
static uint32_t interrupter_checkTimer(uint16_t period, uint16_t compare);
static void interrupter_skipPulse(uint32_t reason);

/**
 * @brief Emergency stop - disable all interrupter output
 *
 * Sets interlock flag to prevent operation, kills all audio synthesis,
 * zeros pulse width parameter, and updates hardware to safe state.
 */
void interrupter_kill(void){
    sysfault.interlock = 1;
    qcw_stop();
    SigGen_killAudio();
    param.pw=0;
    interrupter_updateTR();
}

/**
 * @brief Release interlock to allow interrupter operation
 *
 * Clears the interlock flag. Does not automatically restart operation.
 */
void interrupter_unkill(void){
    sysfault.interlock=0;
}

/** @brief Number of transfer descriptors per channel */
#define N_TD 4

/** @brief DMA channel handles for multi-channel operation */
uint8 ch_dma_Chan[N_CHANNEL];

/** @brief Transfer descriptors for multi-channel DMA */
uint8_t ch_dma_TD[N_CHANNEL][N_TD];

/** @brief DMA bytes per burst for current modulation mode */
#define MODULATION_CUR_BYTES 1

/** @brief DMA bytes per burst for pulse width modulation mode */
#define MODULATION_PW_BYTES  8

/** @brief DMA requests per burst */
#define MODULATION_REQUEST_PER_BURST  1

/**
 * @brief Push critical error alarm and stop UD3
 * @param message Error message string
 * @param val Error value/code
 *
 * Adds alarm to queue with critical priority and calls interrupter_kill().
 * TODO: Make this a global function for use throughout codebase.
 */
void critical_error(const char *message, int32_t val) {
    alarm_push(ALM_PRIO_CRITICAL, message, val);
    interrupter_kill();
}

/**
 * @brief One-time initialization of interrupter hardware and DMA
 *
 * Initializes:
 * - Signal generator and duty compressor
 * - Op-amp for analog feedback
 * - PWM timer with safe default values (65000 period, minimal on-time)
 * - DMA channel for automated PWM register updates (4 TDs in circular chain)
 *
 * DMA transfers int1_prd and int1_cmp to interrupter1 PWM component registers.
 * Must be called once at system startup.
 */
void initialize_interrupter(void) {
    //initialize both signal generator and duty compressor
    SigGen_init();
    Comp_init();
    
    Opamp_2_Start();
    
	interrupter1_WritePeriod(65000);
	interrupter1_WriteCompare(64999);      // pwm1 will be true for one clock, then false.  int1_prd - int1_cmp is the on time for the pulse.

	//Start up timers
	interrupter1_Start();
    
    configure_interrupter();
}

/**
 * @brief Initialize interrupter to safe default state
 *
 * Kills interrupter output, sets large period (65000) and minimal compare
 * value (64999) for safe 1µs pulse width. Used during configuration changes
 * or fault recovery.
 */
void interrupter_init_safe(){
        // Safe defaults in case anything fails.
    interrupter_kill();

  	//initialize the PWM generators for safe PW and PRD
	interrupter1_WritePeriod(65000);
	interrupter1_WriteCompare(64999);      // pwm1 will be true for one clock, then false.  int1_prd - int1_cmp is the on time for the pulse.
  
}

/**
 * @brief Configure interrupter based on current parameter settings
 *
 * Initializes to safe state, calculates minimum transient mode period from
 * configured maximum PRF (pulse repetition frequency), and disables interrupter.
 * Called when EEPROM is loaded or interrupter settings change.
 */
void configure_interrupter()
{

    //Init interrupter to some safe values
    interrupter_init_safe();

    // The minimum interrupter period for transient mode in clock ticks (which are equal to microseconds here).
	if(configuration.max_tr_prf){
		params.min_tr_prd = INTERRUPTER_CLK_FREQ / configuration.max_tr_prf;
	}else{
		params.min_tr_prd = 0;
	}
    
    // Disable interrupter
    interrupter.mode = INTR_MODE_OFF;
}

inline uint32_t interrupter_isQCWActive(){
    return interrupter1_control_Control & INT_QCW_EN;
}

void interrupter_setQCWBit(uint32_t bit){
    //are we switching on or off?
    if(bit){
        //is this actually a qcw coil?
        if(configuration.is_qcw){
            //yep => safe to enable
	        interrupter1_control_Control = INT_QCW_EN;
        }else{
            //tell RTOS in debug mode that something is wrong (QCW enable called without a qcw coil)
            configASSERT(0);
            return;
        }
    }else{
	    interrupter1_control_Control = INT_KILL_ALL;
    }
}

/**
 * @brief Fire a single pulse with specified parameters (scaled volume)
 * @param pw Pulse width in microseconds
 * @param vol Volume (0 to INT16_MAX, scaled to current limit DAC)
 *
 * Generates a single transient-mode pulse. Volume is scaled to DAC value
 * based on min/max current limit settings. Enforces max_tr_pw safety limit.
 * Returns immediately if fault exists or external interrupter is active.
 * Updates hardware with atomic interrupt disable during register writes.
 */
void interrupter_oneshot(uint32_t pw, uint32_t vol) {
    if(configuration.ext_interrupter) return;
    
    //calculate the required dac value from the pulses target volume
    uint32_t targetDacValue = 0;
	if (vol < MAX_VOL) {
		targetDacValue = params.min_tr_cl_dac_val + ((vol * params.diff_tr_cl_dac_val) >> 15);
        if(targetDacValue > params.max_tr_cl_dac_val) targetDacValue = params.max_tr_cl_dac_val;
	} else {
		targetDacValue = params.max_tr_cl_dac_val;
	}
    
    //trigger the pulse
    interrupter_oneshotRaw(pw, targetDacValue);
}

/**
 * @brief Fire a single pulse with raw DAC value (no scaling)
 * @param pw_us Pulse width in microseconds
 * @param dacValue_counts Raw DAC value in counts for current limit
 *
 * Generates a single pulse with direct DAC control (no volume scaling).
 * Used for precise current limit control. Enforces max_tr_pw safety limit.
 * Returns immediately if fault exists or external interrupter is active.
 */
void interrupter_oneshotRaw(uint32_t pw_us, uint32_t dacValue_counts) {
	//is sysfault triggered, extInt enabled or this a qcw coil?
	if (configuration.ext_interrupter || configuration.is_qcw) return;

	//is the set current still valid?
	if (dacValue_counts > params.max_tr_cl_dac_val) {
		dacValue_counts = params.max_tr_cl_dac_val;
	}

	//is the period still valid?
	if (pw_us > configuration.max_tr_pw) {
		pw_us = configuration.max_tr_pw;
	}

	//compute period and compare register values, without wrapping around
	uint16_t period;
	uint16_t compare;
	if (!interrupter_calcTimer(pw_us, param.offtime, &period, &compare)) {
		interrupter_skipPulse(INT_SKIP_RANGE);
		return;
	}

	CyGlobalIntDisable;

	//is the interrupter already active? Checked with interrupts off: a pulse started from the pulse ISR between a
	//check and the register writes below would get its compare value changed while it runs, and be triggered again
	if (interrupter1_status_Read() & INT_STATUS_BUSY) {
		CyGlobalIntEnable;
		return;
	}

	//update dac value
	ct1_dac_val[0] = dacValue_counts;

	//update int timer value
	interrupter1_WritePeriod(period);
	interrupter1_WriteCompare(compare);

	//last check before the trigger: the on time the timer will actually run with
	uint32_t problem = interrupter_checkTimer(period, compare);
	if (problem) {
		interrupter1_WritePeriod(INT_SAFE_PERIOD);
		interrupter1_WriteCompare(INT_SAFE_COMPARE);
		CyGlobalIntEnable;
		interrupter_skipPulse(problem);
		return;
	}

	//trigger pulse
	interrupter1_control_Control = INT_TRIG;
	interrupter1_control_Control = INT_KILL_ALL;

	CyGlobalIntEnable;

#ifdef SIMULATOR
	//Feed the simulated CT1 peak detector so autotune sees a pulse response.
	sim_hw_oneshot(pw_us, ct1_dac_val[0]);
#endif
}

/** @brief Pulses skipped by the checks in interrupter_oneshotRaw() (reported as an alarm by the fault task) */
volatile uint32_t interrupter_skippedPulses = 0;
/** @brief Why the last pulse was skipped (INT_SKIP_*) */
volatile uint32_t interrupter_lastSkipReason = 0;

/**
 * @brief Count a skipped pulse
 * @param reason INT_SKIP_* code
 *
 * Called from the pulse ISR, so no alarm here (alarm_push is not ISR safe): tsk_fault reports it.
 */
static void interrupter_skipPulse(uint32_t reason) {
	interrupter_lastSkipReason = reason;
	interrupter_skippedPulses++;
}

/**
 * @brief Timer register values for one pulse
 * @param pw_us On time in microseconds
 * @param offtime_us Minimum time after the pulse before the next one can start
 * @param period Period register value
 * @param compare Compare register value
 * @return pdFALSE if the values don't fit the 16 bit timer (nothing is written then)
 *
 * The timer counts down from period, the output is on while the counter is above compare: on time = period - compare.
 * The 3 counts of latency are taken off the period. Calculated in 32 bit, so nothing wraps around: a wrapped period
 * or compare value can turn into a pulse of up to 65 ms.
 */
static uint32_t interrupter_calcTimer(uint32_t pw_us, uint32_t offtime_us, uint16_t *period, uint16_t *compare) {
	if (pw_us > INT_PW_HARD_MAX_US) return pdFALSE;
	//the compare value can't go below 0 (offtime has a minimum of 3 anyway)
	if (offtime_us < INT_TIMER_LATENCY) offtime_us = INT_TIMER_LATENCY;
	if (offtime_us > 0xFFFF) return pdFALSE;

	uint32_t prd = offtime_us + pw_us - INT_TIMER_LATENCY;
	if (prd > 0xFFFF) return pdFALSE;

	*period = (uint16_t) prd;
	*compare = (uint16_t) (prd - pw_us);
	return pdTRUE;
}

/**
 * @brief Checks the timer registers right before a pulse is triggered
 * @param period Period value that was written
 * @param compare Compare value that was written
 * @return 0 if the pulse may be triggered, otherwise the INT_SKIP_* reason
 *
 * Reads the registers back (the period is in datapath FIFO 0, which the PWM component sets up as a single register,
 * so reading it doesn't change it) and checks the on time they give against the maximum pulse width.
 */
static uint32_t interrupter_checkTimer(uint16_t period, uint16_t compare) {
	uint16_t actualPeriod = interrupter1_ReadPeriod();
	uint16_t actualCompare = interrupter1_ReadCompare();

	if (actualPeriod != period || actualCompare != compare) return INT_SKIP_READBACK;
	if (actualCompare > actualPeriod) return INT_SKIP_READBACK;

	uint32_t onTime = (uint32_t) actualPeriod - actualCompare;
	if (onTime > configuration.max_tr_pw || onTime > INT_PW_HARD_MAX_US) return INT_SKIP_TOO_LONG;
	return 0;
}

/**
 * @brief Update interrupter for external input mode
 *
 * Configures hardware to accept external gate/trigger signals. Sets current
 * limit DAC to maximum and pulse width to configured max_tr_pw. External
 * signal controls actual pulse timing. Supports normal and inverted polarity
 * based on configuration.ext_interrupter (0=off, 1=normal, 2=inverted).
 */
void interrupter_update_ext() {

	ct1_dac_val[0] = params.max_tr_cl_dac_val;
    
    //set the pulsewidth timer to the maximum the coil can do
    uint32_t pw = configuration.max_tr_pw;
    
    //TODO is this actually necessary? We would only be enforcing this offtime when the interrupter off signal comes from the timer itself
	uint16_t period;
	uint16_t compare;
	if (!interrupter_calcTimer(pw, param.offtime, &period, &compare)) {
		//doesn't fit the timer: leave the external input off
		alarm_push(ALM_PRIO_CRITICAL, "INT: max_tr_pw + offtime too long for the timer, external interrupter not enabled", pw);
		CyGlobalIntDisable;
		interrupter1_WritePeriod(INT_SAFE_PERIOD);
		interrupter1_WriteCompare(INT_SAFE_COMPARE);
		interrupter1_control_Control = INT_KILL_ALL;
		CyGlobalIntEnable;
		return;
	}

	/* Update Interrupter PWMs with new period/pw */
	CyGlobalIntDisable;
	interrupter1_WritePeriod(period);
	interrupter1_WriteCompare(compare);

    switch(configuration.ext_interrupter){
        case 0:
            interrupter1_control_Control = INT_KILL_ALL;
        break;
        case 1:
            interrupter1_control_Control = INT_EXT_ENA;
        break;
        case 2:
            interrupter1_control_Control = INT_EXT_ENA | INT_EXT_INV;
        break;
    }
  
    CyGlobalIntEnable;
}

/**
 * @brief Callback when external interrupter setting changes
 * @param params Parameter array (unused)
 * @param index Parameter index (unused)
 * @param handle Terminal handle (unused)
 * @return pdPASS
 *
 * If external interrupter enabled: pushes warning alarm and configures hardware.
 * If disabled: halts tesla coil operation and disables interrupter control.
 */
uint8_t callback_ext_interrupter(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    if(configuration.ext_interrupter){
        alarm_push(ALM_PRIO_WARN, "INT: External interrupter active", configuration.ext_interrupter);
        interrupter_update_ext();
    }else{
        uint8 sfflag = system_fault_Read();
        sysflt_set(pdFALSE); //halt tesla coil operation during updates!
        interrupter1_control_Control = INT_KILL_ALL;
        system_fault_Control = sfflag;
    }
    return pdPASS;
}

/**
 * @brief Callback when modulation mode parameter changes
 * @param params Parameter array (unused)
 * @param index Parameter index (unused)
 * @param handle Terminal handle (unused)
 * @return pdPASS
 *
 * Note: Modulation mode changes (PW vs current) no longer supported.
 */
uint8_t callback_interrupter_mod(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    //modulation change no longer supported!
    
    return pdPASS;
}

/**
 * @brief Update signal generator with current TR (transient) mode parameters
 *
 * Pushes pulse width, volume, frequency, and burst parameters from param struct
 * to the signal generator. Interrupter no longer generates pulses directly in TR
 * mode - all pulse generation delegated to SigGen. Returns early if not in TR mode
 * or if period (pwd) is zero (to avoid division by zero).
 */
void interrupter_updateTR() {
    //are we in tr mode?
    if(param.synth != SYNTH_TR) return;
    
    //interrupter no longer generates pulses itself, thats all done by siggen. So instead of updating the hardware we just update siggen with the new TR parameters
    if(param.pwd == 0) return;
    int32_t frequency_dHz = 10000000 / param.pwd;
    SigGen_setVoiceTR(1, param.pw, MAX_VOL, frequency_dHz, param.burst_on * 1000, (param.burst_on == 0) ? 0 : param.burst_off * 1000);
}

/**
 * @brief Callback when synthesizer mode parameter changes
 * @param params Parameter array (unused)
 * @param index Parameter index (unused)
 * @param handle Terminal handle (unused)
 * @return pdTRUE (accept change)
 *
 * Resets both MIDI and SID processors and switches signal generator to new mode.
 * Mode options: SYNTH_OFF, SYNTH_TR, SYNTH_MIDI, SYNTH_SID.
 */
uint8_t callback_SynthFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    //this also needs to reset both vms and sid
    SidProcessor_resetSid();
    MidiProcessor_resetMidi();
    SigGen_switchSynthMode(param.synth);
    return 1;
}

/**
 * @brief Callback when pulse width or period parameters change
 * @param params Parameter array (unused)
 * @param index Parameter index (unused)
 * @param handle Terminal handle (unused)
 * @return pdPASS
 *
 * Handles parameter changes in pulse width (pw) or period (pwd). Routes update
 * to appropriate subsystem based on current mode:
 * - External interrupter: Updates external gate configuration
 * - TR mode: Updates signal generator TR parameters
 * - MIDI mode: Notifies MIDI processor of pulse width change
 */
uint8_t callback_PWFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle) {
    
   if(configuration.ext_interrupter){
        interrupter_update_ext();
    }else if(param.synth == SYNTH_TR){
        interrupter_updateTR();
    }else if(param.synth == SYNTH_MIDI){
        VMSW_pulseWidthChangeHandler();
    }

	return pdPASS;
}

/**
 * @brief Callback when volume parameter changes
 * @param params Parameter array (unused)
 * @param index Parameter index (unused)
 * @param handle Terminal handle (unused)
 * @return pdPASS
 *
 * Updates master volume in signal generator. Volume is percentage of maximum
 * current limit (0-100%).
 */
uint8_t callback_VolFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle) {
    SigGen_setMasterVol(param.vol);
	return pdPASS;
}

/**
 * @brief Callback when burst mode parameters change
 * @param params Parameter array (unused)
 * @param index Parameter index (unused)
 * @param handle Terminal handle (unused)
 * @return pdPASS
 *
 * Triggered by changes to burst_on or burst_off parameters. Updates signal
 * generator with new burst timing in TR mode.
 */
uint8_t callback_BurstFunction(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle) {
    interrupter_updateTR();
	return pdPASS;
}


/**
 * @brief CLI command to start or stop transient (TR) mode
 * @param handle Terminal handle for output
 * @param argCount Number of arguments (expects 1)
 * @param args Argument array: args[0] = "start" or "stop"
 * @return TERM_CMD_EXIT_SUCCESS
 *
 * Usage: `tr start` - Switch to TR mode and configure signal generator
 *        `tr stop`  - Switch to SYNTH_OFF mode and halt output
 *
 * TR mode is the classic continuous interrupter mode with configurable pulse
 * width, period, and burst timing.
 */
uint8_t CMD_tr(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("Transient [start/stop]");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(strcmp(args[0], "start") == 0){
        //switch synth to tr mode
        param.synth = SYNTH_TR;
        SigGen_switchSynthMode(param.synth);
        
        interrupter_updateTR();
        
		ttprintf("Transient Enabled\r\n");
       
    }else if(strcmp(args[0], "stop") == 0){
        //switch synth off
        param.synth = SYNTH_OFF;
        SigGen_switchSynthMode(param.synth);
        
        ttprintf("Transient Disabled\r\n");    
 
	}
    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief CLI command to fire a single pulse with specified parameters
 * @param handle Terminal handle for output
 * @param argCount Number of arguments (expects 2)
 * @param args Argument array: args[0] = ontime (µs), args[1] = volume (0-INT16_MAX)
 * @return TERM_CMD_EXIT_SUCCESS on success, TERM_CMD_EXIT_ERROR on invalid input
 *
 * Usage: `oneshot <ontime_us> <volume>`
 *
 * Volume is interpreted as SigGen volume (0 to INT16_MAX), mapped to current
 * limit DAC values. Ontime must be positive and within safety limits.
 */
uint8_t CMD_oneshot(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    if (argCount != 2) {
        ttprintf("Usage: oneshot <ontime> <volume>\n\r");
        return TERM_CMD_EXIT_ERROR;
    }
    char* end_ptr = 0;
    unsigned ontime_us = strtoul(args[0], &end_ptr, 10);
    unsigned volume = strtoul(args[1], &end_ptr, 10);
    if (ontime_us == 0 || volume == 0) {
        ttprintf("Expected volume and ontime to be positive\n\r");
        return TERM_CMD_EXIT_ERROR;
    }
    SigGen_pulseData_t pulse = {
        // Does not matter for single shot, just make it "big enough" for the siggen to be happy
        .period = SIGGEN_MIN_PERIOD,
        .onTime = ontime_us,
        .current = volume,
    };
    SigGen_queuePulse(&pulse);
    return TERM_CMD_EXIT_SUCCESS;
}
