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
 * @file autotune.c
 * @brief Primary coil frequency sweep implementation
 * 
 * Implements automated frequency tuning through current response measurement.
 * Sweeps across a frequency range, measures primary current at each point,
 * and identifies the resonant peak. Results are displayed graphically in
 * both VT100 (Braille) and Teslaterm terminal modes.
 */

#include <device.h>
#include <math.h>
#include "helper/printf.h"

#include "ZCDtoPWM.h"
#include "autotune.h"
#include "helper/brailledraw.h"
#include "helper/teslaterm.h"
#include "cli_common.h"
#include "interrupter.h"
#include "tasks/tsk_fault.h"
#include "telemetry.h"
#include "tasks/tsk_analog.h"
#include "tasks/tsk_overlay.h"
#include "tasks/tsk_cli.h"
#include "tasks/tsk_min.h"
#include "min_id.h"
#include "autotune_peaks.h"

/** @defgroup autotune_constants Autotune Display Constants
 * @{
 */
#define FREQ 0  /**< Frequency index */
#define CURR 1  /**< Current index */

#define TTERM_HEIGHT 300L  /**< Teslaterm chart height in pixels */
#define TTERM_WIDTH 400L   /**< Teslaterm chart width in pixels */

#define OFFSET_X 20  /**< Chart X-axis offset */
#define OFFSET_Y 20  /**< Chart Y-axis offset */
/** @} */

/**
 * @brief Internal function to run ADC frequency sweep
 * @param F_min Minimum frequency in 0.1kHz units (e.g., 1000 = 100kHz)
 * @param F_max Maximum frequency in 0.1kHz units
 * @param pulsewidth Pulse width in microseconds
 * @param delay Delay between pulses in milliseconds
 * @param handle Terminal handle for output
 * @return Frequency of peak current response in 0.1kHz units
 */
uint16_t run_adc_sweep(uint16_t F_min, uint16_t F_max, uint16_t pulsewidth, uint8_t delay, TERMINAL_HANDLE * handle);

static uint8_t tune_sweep(TERMINAL_HANDLE * handle);

/*
 * Set while a sweep (tune, tune sweep, the wizard's sweep) has start_freq, min_fb_current, start_cycles and
 * max_fb_errors changed: a second sweep would take those as the settings to restore and keep them.
 */
static volatile uint8_t tune_busy = 0;
#define TUNE_BUSY_OLD 1    /**< run_adc_sweep (tune, wizard): cannot be stopped */
#define TUNE_BUSY_SWEEP 2  /**< tune sweep */
/** "tune stop" from another terminal, or 0x03 / 'q' on the sweeping terminal */
static volatile uint8_t tune_stop_request = 0;

/** Takes tune_busy if it is free (and forgets an old stop request); 0 if a sweep is running */
static uint8_t tune_claim(uint8_t kind){
    uint8_t ok = 0;
    taskENTER_CRITICAL();
    if(!tune_busy){
        tune_busy = kind;
        tune_stop_request = 0;
        ok = 1;
    }
    taskEXIT_CRITICAL();
    return ok;
}


/**
 * @brief Terminal command for primary coil frequency tuning
 * @param handle Terminal handle
 * @param argCount Number of arguments
 * @param args Command arguments
 * @return TERM_CMD_EXIT_SUCCESS
 * 
 * Performs automated frequency sweep to find primary resonant frequency.
 * Requires user confirmation before proceeding (press 'y'). Warns if bus
 * voltage is high (>50V). Results displayed as graph.
 * 
 * @warning Hard-switches the bridge with configured parameters
 */
uint8_t CMD_tune(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    if(argCount && strcmp(args[0], "-?") == 0){
        ttprintf("Usage: tune\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(argCount && strcmp(args[0], "sweep") == 0){
        tune_sweep(handle);
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(argCount && strcmp(args[0], "stop") == 0){
        if(tune_busy == TUNE_BUSY_SWEEP){
            tune_stop_request = 1;
            ttprintf("Stopping the tune sweep\r\n");
        }else if(tune_busy){
            ttprintf("The running sweep (tune) cannot be stopped\r\n");
        }else{
            ttprintf("No tune sweep is running\r\n");
        }
        return TERM_CMD_EXIT_SUCCESS;
    }

    ttprintf("Warning: The bridge will switch hard, make sure that the bus voltage is appropriate\r\n");
    uint32_t busVolts = tt.n.bus_v.value / tt.n.bus_v.divider;
    if(busVolts > 50) ttprintf("%s%sTHE BUS VOLTAGE IS PRETTY HIGH (%dV), MAKE SURE YOU KNOW WHAT YOU'RE DOING%s\r\n", TERM_getVT100Code(_VT100_BACKGROUND_COLOR, _VT100_RED), TERM_getVT100Code(_VT100_BLINK, 0), busVolts, TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
    ttprintf("Press [y] to proceed\r\n");
    port_str * ptr = handle->port;
    
    if(getch(handle, portMAX_DELAY) != 'y'){
        ttprintf("Tune aborted\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    if(ptr->term_mode == PORT_TERM_TT){
        send_chart_clear(handle, "Tuning");
        
    }
    ttprintf("Start sweep:\r\n");

	run_adc_sweep(param.tune_start, param.tune_end, param.tune_pw, param.tune_delay, handle);
    if(portM->term_mode != PORT_TERM_VT100){
        ttprintf("Type cls to go back to normal telemetry chart\r\n");
    }

    return TERM_CMD_EXIT_SUCCESS;
}

/**
 * @brief Draw Teslaterm chart axes and grid
 * @param handle Terminal handle
 * 
 * Draws white coordinate axes with grid lines for frequency sweep display.
 */
void autotune_draw_d(TERMINAL_HANDLE * handle){
    uint16_t f;
    send_chart_line(OFFSET_X, TTERM_HEIGHT+OFFSET_Y, TTERM_WIDTH+OFFSET_X, TTERM_HEIGHT+OFFSET_Y, TT_COLOR_WHITE, handle);
    send_chart_line(OFFSET_X, OFFSET_Y, OFFSET_X, TTERM_HEIGHT+OFFSET_Y, TT_COLOR_WHITE, handle);

	for (f = 0; f <= TTERM_HEIGHT; f += 25) {
		send_chart_line(OFFSET_X, f+OFFSET_Y, OFFSET_X-10, f+OFFSET_Y, TT_COLOR_WHITE, handle);
        send_chart_line(OFFSET_X, f+OFFSET_Y, TTERM_WIDTH+OFFSET_X, f+OFFSET_Y, TT_COLOR_GRAY, handle);
	}

}
/** @brief Number of frequency response data columns */
#define COLS 2
/** @brief Number of frequency sweep measurement points */
#define ROWS 128

/**
 * @brief Frequency response data structure
 * 
 * Stores current measurements and corresponding frequencies for
 * all 128 sweep points.
 */
typedef struct freq_struct freq_str;
struct freq_struct {
	uint16_t curr[ROWS];  /**< Current measurements (in 0.1A units) */
	uint16_t freq[ROWS];  /**< Frequency values (in 0.1kHz units) */
};

/**
 * @brief Execute frequency sweep and measure current response
 * @param F_min Minimum frequency in 0.1kHz units (e.g., 1000 = 100kHz)
 * @param F_max Maximum frequency in 0.1kHz units
 * @param pulsewidth Pulse width in microseconds
 * @param delay Delay between pulses in milliseconds
 * @param handle Terminal handle for output
 * @return Frequency of peak current response in 0.1kHz units
 * 
 * Algorithm:
 * 1. Allocates heap memory for frequency response data
 * 2. Saves and modifies system configuration for sweep
 * 3. Sweeps 128 frequency points from F_min to F_max
 * 4. At each frequency:
 *    - Configures PWM for frequency
 *    - Fires multiple oneshot pulses (configuration.autotune_s)
 *    - Measures and averages primary current
 * 5. Restores original configuration
 * 6. Finds peak current frequency
 * 7. Displays graph (VT100 Braille or Teslaterm)
 * 8. Returns peak frequency
 * 
 * @note Temporarily modifies configuration.start_freq, min_fb_current,
 *       start_cycles, and max_fb_errors during sweep
 */
uint16_t run_adc_sweep(uint16_t F_min, uint16_t F_max, uint16_t pulsewidth, uint8_t delay, TERMINAL_HANDLE * handle) {

	if (handle == NULL) {
		return 0;
	}

	if (F_min > F_max) {
		ttprintf("Error: F_min must be <= F_max\r\n");
		return 0;
	}

	if (configuration.autotune_s == 0) {
		ttprintf("Error: autotune_s cannot be zero\r\n");
		return 0;
	}

	if (sysfault.interlock || tsk_fault_is_fault()) {
		ttprintf("Error: cannot tune while a fault is latched\r\n");
		return 0;
	}

	if (!tune_claim(TUNE_BUSY_OLD)) {
		ttprintf("Error: a tune sweep is running\r\n");
		return 0;
	}

    freq_str *freq_resp;
    freq_resp = pvPortMalloc(sizeof(freq_str));
    if(freq_resp==NULL){
        ttprintf("Malloc failed\r\n");
        tune_busy = 0;
        return 0;
    }

    uint16_t original_freq;
	uint16_t original_current;
	uint16_t original_max_fb_errors;
	uint8_t original_lock_cycles;
    
    //TODO figure out if this still works
    //interrupter_DMA_mode(INTR_DMA_TR);

	//units for frequency are 0.1kHz (so 1000 = 100khz).  Pulsewidth in uS
	uint16_t f;
	uint8_t n;
	float current_buffer = 0;
    
	//store the original setting, restore it after the sweep
	original_freq = configuration.start_freq;
	original_current = configuration.min_fb_current;
	original_lock_cycles = configuration.start_cycles;
	original_max_fb_errors = configuration.max_fb_errors;
    
    //set configuration of fb current detector to ignore missing feedback
	configuration.start_cycles = 0;
	configuration.max_fb_errors = 0;
    
    //we also need to prevent pwm switching to feedback, for this we set the threshold current to a very high value. 
    //If the current increases to this level pulseskipping would start to happen (and the IGBTs probably die :P) so it's not going to affect the operation of the tune command
	configuration.min_fb_current = configuration.max_tr_current;

	//max_response = 0;
	for (f = 0; f < ROWS; f++) {
		freq_resp->curr[f] = 0;
	}

	//create frequency table based on F_max, F_min, 128 values, [f],[0] holds frequency, [f],[1] holds amplitude response

	for (f = 0; f < ROWS; f++) {
		current_buffer = 0;
		//this generates the requested trial frequency for the table entry, starting at Fmin and working our way up to Fmax
		freq_resp->freq[f] = (((F_max - F_min) * (f + 1)) >> 7) + F_min;

		configuration.start_freq = freq_resp->freq[f];
		configure_ZCD_to_PWM();

		for (n = 0; n < configuration.autotune_s; n++) {

			//command a one shot

			interrupter_oneshot(pulsewidth, configuration.max_tr_current);

			vTaskDelay(delay / portTICK_PERIOD_MS);

			current_buffer += CT1_Get_Current_f();
		}
		freq_resp->curr[f] = round(current_buffer / (float)configuration.autotune_s * 10);
		ttprintf("Frequency: %i00Hz Current: %4i,%iA     \r", freq_resp->freq[f], freq_resp->curr[f] / 10, freq_resp->curr[f] % 10);
	}
	ttprintf("\r\n");

	//clear feedback errors caused by tuning
	feedback_error_cnt = 0;
	//restore original configuration
	configuration.start_freq = original_freq;
	configuration.start_cycles = original_lock_cycles;
	configuration.min_fb_current = original_current;
	configuration.max_fb_errors = original_max_fb_errors;

	configure_ZCD_to_PWM();
	uint8_t was_killed = sysfault.interlock;
	interrupter_init_safe();
	sysfault.interlock = was_killed;
	tune_busy = 0;
	//interrupter_DMA_mode(original_dma_mode);

	//search max current
	uint16_t max_curr = 1;
	uint8_t max_curr_num = 0;
	for (f = 0; f < ROWS; f++) {
		if (freq_resp->curr[f] > max_curr) {
			max_curr = freq_resp->curr[f];
			max_curr_num = f;
		}
	}
    

	//Draw Diagram TODO: y axis scale :)

    if(portM->term_mode == PORT_TERM_VT100){
        braille_malloc(handle);
        braille_clear();
	    braille_line(0, 63, 127, 63);
	    braille_line(0, 0, 0, 63);
    	for (f = 0; f < PIX_HEIGHT; f += 4) {
    		braille_line(0, f, 2, f);
    	}
    	for (f = 0; f < PIX_WIDTH; f += 4) {
    		braille_line(f, PIX_HEIGHT - 1, f, PIX_HEIGHT - 3);
    	}

    	for (f = 1; f < ROWS; f++) {
    		if (max_curr > 0) {
    			braille_line(f - 1, ((PIX_HEIGHT - 1) - ((PIX_HEIGHT - 1) * freq_resp->curr[f-1]) / max_curr), f, ((PIX_HEIGHT - 1) - ((PIX_HEIGHT - 1) * freq_resp->curr[f]) / max_curr));
    		}
    	}
    	braille_draw(handle);
    	for (f = 0; f < PIX_WIDTH / 2; f += 4) {
    		if (!f) {
    			ttprintf("%i", freq_resp->freq[f*2]);
    		} else {
    			ttprintf("%4i", freq_resp->freq[f*2]);
    		}
    	}
        braille_free(handle);
    }else{
		char buffer[60];

        float step_w = (float)TTERM_WIDTH/128;
        
        float x_val_1;
        float x_val_2;
        autotune_draw_d(handle);
        
        //Draw x grid
        for (f = 0; f < ROWS; f+=8) {
            x_val_1 = f*step_w;
            send_chart_line(x_val_1+OFFSET_X, OFFSET_Y, x_val_1+OFFSET_X, TTERM_HEIGHT+OFFSET_Y, TT_COLOR_GRAY, handle);
    	}
        f=ROWS-1;
        x_val_1 = f*step_w;
        send_chart_line(x_val_1+OFFSET_X, OFFSET_Y, x_val_1+OFFSET_X, TTERM_HEIGHT+OFFSET_Y, TT_COLOR_GRAY, handle);
        
        //Draw line
    	for (f = 0; f < ROWS-1; f++) {
            x_val_1 = f*step_w;
            x_val_2 = (f+1)*step_w;
    		if (max_curr > 0) {
    			send_chart_line(x_val_1+OFFSET_X, ((TTERM_HEIGHT - 1) - ((TTERM_HEIGHT - 1) * freq_resp->curr[f]) / max_curr)+OFFSET_Y, x_val_2+OFFSET_X, ((TTERM_HEIGHT - 1) - ((TTERM_HEIGHT - 1) * freq_resp->curr[f+1]) / max_curr)+OFFSET_Y, TT_COLOR_GREEN, handle);
    		}
    	}
        
        //Draw text
    	for (f = 0; f < ROWS; f+=8) {
            x_val_1 = f*step_w;
            snprintf(buffer, sizeof(buffer), "%i,%i", freq_resp->freq[f]/10,freq_resp->freq[f]%10);
    		send_chart_text_center(x_val_1+OFFSET_X,OFFSET_Y+TTERM_HEIGHT+20,TT_COLOR_WHITE,8,buffer,handle);
            send_chart_line(x_val_1+OFFSET_X, TTERM_HEIGHT+OFFSET_Y, x_val_1+OFFSET_X, TTERM_HEIGHT +10+OFFSET_Y, TT_COLOR_WHITE, handle);
    	}
        f=ROWS-1;
        x_val_1 = f*step_w;
        snprintf(buffer, sizeof(buffer), "%i,%i", freq_resp->freq[f]/10,freq_resp->freq[f]%10);
    	send_chart_text_center(x_val_1+OFFSET_X,OFFSET_Y+TTERM_HEIGHT+20,TT_COLOR_WHITE,8,buffer,handle);
        send_chart_line(x_val_1+OFFSET_X, TTERM_HEIGHT+OFFSET_Y, x_val_1+OFFSET_X, TTERM_HEIGHT +10+OFFSET_Y, TT_COLOR_WHITE, handle);
        x_val_1+=15;
        send_chart_text(x_val_1+OFFSET_X,OFFSET_Y+TTERM_HEIGHT+20,TT_COLOR_WHITE,8,"khz",handle);
        
        uint16_t curr_inc = max_curr / 11;
        int32_t act_curr = max_curr;
        for (f = 0; f <= TTERM_HEIGHT; f += 25) {
            if(act_curr < 0) act_curr = 0;
            snprintf(buffer, sizeof(buffer), "%i,%iA", act_curr / 10, act_curr % 10);
            act_curr -= curr_inc;
            send_chart_text(OFFSET_X-15,f+OFFSET_Y-4,TT_COLOR_WHITE,8,buffer,handle);
	    }

    }
    
	ttprintf("\r\nFound Peak at: %i00Hz\r\n", freq_resp->freq[max_curr_num]);
    uint16_t temp = freq_resp->freq[max_curr_num];
    vPortFree(freq_resp);
    return temp;
}

/*
 * "tune sweep" (feature tune_data=1): the sweep for Teslaterm's tuning view. Same measurement as "tune" with the
 * stored parameters, but the points are sent as data and the firmware finds the peaks. No prompt (Teslaterm asks the
 * user), no text except a one-line reason when it refuses, no drawing. Only in Teslaterm mode (tterm start).
 *
 * Frames ("FF len type data", multi-byte values little-endian like all Teslaterm frames):
 *   TT_TUNE_START: version u8 (2), points u16, f_start u16, f_end u16 (0.1 kHz), pulse width u16 (us, after the
 *                  max_tr_pw clamp), delay u16 (ms), samples per point u8, bus voltage u16 (V)
 *   TT_TUNE_POINT: index u16, frequency u16 (0.1 kHz), current u16 (0.1 A, average of the samples)
 *   TT_TUNE_END:   status u8, reason u8, peak count u8, per peak: frequency u16, current u16, index u16 (by frequency)
 * A refused sweep sends the reason line and TT_TUNE_END alone (no TT_TUNE_START).
 *
 * Points: min(128, tune_end - tune_start + 1), from tune_start to tune_end inclusive:
 * f(i) = tune_start + round((tune_end - tune_start) * i / (points - 1)). ("tune" starts one step above tune_start.)
 *
 * Stop: "tune stop" on another terminal, or 0x03 or 'q' on the sweeping terminal (its other input is dropped while the
 * sweep runs). Checked before every pulse, so a sweep stops within one tune_delay. The sweep also ends when a fault or
 * the kill bit latches, ena_ext_int or qcw_coil is switched on, the connection closes or a frame can't be sent for
 * TUNE_TX_TIMEOUT_MS. Every end after the start restores the settings like "tune" does (start_freq, min_fb_current,
 * start_cycles, max_fb_errors, feedback errors cleared, interrupter stopped with the kill bit as it was) before
 * TT_TUNE_END is sent. A sweep that ended early reports no peaks.
 *
 * While it runs, the terminal it runs on sends no telemetry (the command holds the terminal like "tune" does).
 *
 * Current limit (version 2): every pulse of the sweep is limited to TUNE_SWEEP_LIMIT_PCT % of max_tr_current (the
 * CT1 comparator, as a DAC value: TUNE_SWEEP_LIMIT_PCT % of max_tr_cl_dac_val, rounded down, at least 1). A sweep
 * measures where the coil resonates, it doesn't need the full current. A pulse that reaches the limit was cut short,
 * so its reading says nothing about the resonance: a reading of at least TUNE_SWEEP_TRIP_PCT % of the limit is checked
 * with one more pulse at the same frequency (one noisy reading doesn't end a sweep). If that one reaches it too, the
 * sweep ends at once: the point is sent with the second reading (the last TT_TUNE_POINT is where the limit was
 * reached), the settings are restored, and TT_TUNE_END has status 2, reason 7 and no peaks. If the second reading is
 * lower, it replaces the first. So every point of a completed sweep is below the limit. (Version 1 pulsed with
 * interrupter_oneshot(pw, max_tr_current), which reads max_tr_current as a volume: about min_tr_current.)
 */
#define TUNE_SWEEP_VERSION 2
/** Current limit of the sweep's pulses, % of max_tr_current */
#define TUNE_SWEEP_LIMIT_PCT 30
/** A reading of at least this % of the sweep's current limit counts as reaching it (DAC and ADC tolerances) */
#define TUNE_SWEEP_TRIP_PCT 95
#define TUNE_SWEEP_POINTS 128
/** A frame that can't be sent for this long ends the sweep (the other side stopped reading) */
#define TUNE_TX_TIMEOUT_MS 2000
/** Smallest current the sweep can tell from nothing, in ADC counts of the CT1 peak detector */
#define TUNE_NOISE_FLOOR_COUNTS 3

#define TUNE_STATUS_COMPLETE 0
#define TUNE_STATUS_STOPPED 1
#define TUNE_STATUS_FAILED 2

#define TUNE_REASON_NONE 0
#define TUNE_REASON_FAULT 1
#define TUNE_REASON_EXT_INTERRUPTER 2
#define TUNE_REASON_QCW 3
#define TUNE_REASON_INVALID 4
#define TUNE_REASON_NO_CURRENT 5
#define TUNE_REASON_OTHER 6
#define TUNE_REASON_CURRENT_LIMIT 7

typedef struct {
    uint16_t curr[TUNE_SWEEP_POINTS];
    uint16_t freq[TUNE_SWEEP_POINTS];
    uint32_t work[2 * TUNE_SWEEP_POINTS];
} tune_sweep_data;

/** Can frames still reach Teslaterm on this terminal? */
static uint8_t tune_link_ok(TERMINAL_HANDLE * handle){
    port_str * port = portM;
    if(port->tx == NULL) return 0;
    //a MIN socket that closes is set back to VT100
    if(port->term_mode != PORT_TERM_TT) return 0;
    if(port->type == PORT_TYPE_MIN && port->num < NUM_MIN_CON && socket_info[port->num].socket != SOCKET_CONNECTED) return 0;
    return 1;
}

/** Sends len bytes as a whole or not at all; never blocks for longer than TUNE_TX_TIMEOUT_MS. 1 if sent */
static uint8_t tune_send(TERMINAL_HANDLE * handle, const uint8_t * buf, uint16_t len){
    port_str * port = portM;
    TickType_t start = xTaskGetTickCount();
    while(tune_link_ok(handle)){
        if(xStreamBufferSpacesAvailable(port->tx) >= len){
            return xStreamBufferSend(port->tx, buf, len, 0) == len;
        }
        if((TickType_t)(xTaskGetTickCount() - start) >= pdMS_TO_TICKS(TUNE_TX_TIMEOUT_MS)) return 0;
        vTaskDelay(2);
    }
    return 0;
}

static void tune_put16(uint8_t * p, uint16_t v){
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void tune_send_end(TERMINAL_HANDLE * handle, uint8_t status, uint8_t reason, const tune_peak_t * peaks,
                          uint8_t count, const uint16_t * freq){
    uint8_t buf[6 + 6 * TUNE_PEAKS_MAX];
    if(count > TUNE_PEAKS_MAX) count = TUNE_PEAKS_MAX;
    buf[0] = 0xFF;
    buf[1] = 4 + 6 * count;
    buf[2] = TT_TUNE_END;
    buf[3] = status;
    buf[4] = reason;
    buf[5] = count;
    for(uint8_t i = 0; i < count; i++){
        tune_put16(&buf[6 + 6*i], freq[peaks[i].index]);
        tune_put16(&buf[8 + 6*i], peaks[i].current);
        tune_put16(&buf[10 + 6*i], peaks[i].index);
    }
    tune_send(handle, buf, 6 + 6 * count);
}

/** Refusal: one text line, then TT_TUNE_END with status 2 */
static void tune_refuse(TERMINAL_HANDLE * handle, uint8_t reason, const char * why){
    char line[100];
    int len = snprintf(line, sizeof(line), "tune sweep refused: %s\r\n", why);
    if(len < 0) len = 0;
    if(len > (int)sizeof(line) - 1) len = sizeof(line) - 1;
    tune_send(handle, (uint8_t*)line, len);
    tune_send_end(handle, TUNE_STATUS_FAILED, reason, NULL, 0, NULL);
}

/**
 * Reads the terminal's input (stop keys) and the conditions that end a sweep.
 * @return 0 to go on, else sets status and reason
 */
static uint8_t tune_check(TERMINAL_HANDLE * handle, uint8_t * status, uint8_t * reason){
    uint8_t c;
    while(xStreamBufferReceive(portM->rx, &c, 1, 0) == 1){
        if(c == 0x03 || c == 'q') tune_stop_request = 1;
    }
    uint8_t r;
    if(tune_stop_request){
        *status = TUNE_STATUS_STOPPED;
        *reason = TUNE_REASON_NONE;
        return 1;
    }else if(sysfault.interlock || tsk_fault_is_fault() || interrupter_linkPaused){
        r = TUNE_REASON_FAULT;      //also the output paused for link silence (watchdog 0)
    }else if(configuration.ext_interrupter){
        r = TUNE_REASON_EXT_INTERRUPTER;
    }else if(configuration.is_qcw){
        r = TUNE_REASON_QCW;
    }else if(!tune_link_ok(handle)){
        r = TUNE_REASON_OTHER;
    }else{
        return 0;
    }
    *status = TUNE_STATUS_FAILED;
    *reason = r;
    return 1;
}

/** TUNE_NOISE_FLOOR_COUNTS of the CT1 peak detector in 0.1 A (as CT1_Get_Current_f), at least 1 */
static uint16_t tune_noise_floor(void){
    float volts = (ADC_peak_CountsTo_Volts(1000) - ADC_peak_CountsTo_Volts(0)) / 1000.0f * TUNE_NOISE_FLOOR_COUNTS;
    float tenths = volts * 10.0f / (float)configuration.ct1_burden * (float)configuration.ct1_ratio * 10.0f;
    if(tenths < 1.0f) return 1;
    if(tenths > 65535.0f) return 65535;
    return (uint16_t)(tenths + 0.5f);
}

static uint8_t tune_sweep(TERMINAL_HANDLE * handle){
    if(portM->term_mode != PORT_TERM_TT){
        ttprintf("tune sweep sends data for Teslaterm; in a terminal use tune\r\n");
        return 0;
    }

    uint16_t f_min = param.tune_start;
    uint16_t f_max = param.tune_end;
    uint32_t pw = param.tune_pw;
    if(pw > configuration.max_tr_pw) pw = configuration.max_tr_pw;
    uint8_t delay = param.tune_delay;
    uint8_t samples = configuration.autotune_s;

    if(!tune_claim(TUNE_BUSY_SWEEP)){
        tune_refuse(handle, TUNE_REASON_OTHER, "a tune sweep is already running");
        return 0;
    }
    uint8_t reason = TUNE_REASON_NONE;
    const char * why = NULL;
    if(sysfault.interlock){
        reason = TUNE_REASON_FAULT;
        why = "the kill bit is set";
    }else if(tsk_fault_is_fault()){
        reason = TUNE_REASON_FAULT;
        why = sysfault.charge ? "the bus is charging" : "a fault is latched";
    }else if(configuration.ext_interrupter){
        reason = TUNE_REASON_EXT_INTERRUPTER;
        why = "the external interrupter is on (ena_ext_int)";
    }else if(configuration.is_qcw){
        reason = TUNE_REASON_QCW;
        why = "the coil is set to QCW (qcw_coil)";
    }else if(f_min >= f_max){
        reason = TUNE_REASON_INVALID;
        why = "tune_start must be below tune_end";
    }else if(samples == 0){
        reason = TUNE_REASON_INVALID;
        why = "autotune_s is 0";
    }else if(pw == 0){
        reason = TUNE_REASON_INVALID;
        why = "the pulse width is 0 (tune_pw or max_tr_pw)";
    }
    tune_sweep_data * d = NULL;
    if(reason == TUNE_REASON_NONE){
        d = pvPortMalloc(sizeof(tune_sweep_data));
        if(d == NULL){
            reason = TUNE_REASON_OTHER;
            why = "out of memory";
        }
    }
    if(reason != TUNE_REASON_NONE){
        tune_refuse(handle, reason, why);
        tune_busy = 0;
        return 0;
    }

    uint32_t range = f_max - f_min;
    uint16_t points = range + 1 < TUNE_SWEEP_POINTS ? range + 1 : TUNE_SWEEP_POINTS;
    for(uint16_t i = 0; i < points; i++){
        d->freq[i] = f_min + (range * i + (points - 1) / 2) / (points - 1);
        d->curr[i] = 0;
    }

    int32_t bus = tt.n.bus_v.divider ? tt.n.bus_v.value / tt.n.bus_v.divider : 0;
    if(bus < 0) bus = 0;
    if(bus > 65535) bus = 65535;

    uint8_t start[17];
    start[0] = 0xFF;
    start[1] = sizeof(start) - 2;
    start[2] = TT_TUNE_START;
    start[3] = TUNE_SWEEP_VERSION;
    tune_put16(&start[4], points);
    tune_put16(&start[6], f_min);
    tune_put16(&start[8], f_max);
    tune_put16(&start[10], pw);
    tune_put16(&start[12], delay);
    start[14] = samples;
    tune_put16(&start[15], bus);
    if(!tune_send(handle, start, sizeof(start))){
        //nobody is listening any more: nothing was changed yet
        vPortFree(d);
        tune_busy = 0;
        return 0;
    }

    //stop pulses that were running (transient mode, music): they would mix with the sweep's pulses
    uint8_t was_killed = sysfault.interlock;
    interrupter_init_safe();
    sysfault.interlock = was_killed;

    //the same settings as "tune" (run_adc_sweep), restored the same way
    uint16_t original_freq = configuration.start_freq;
    uint16_t original_current = configuration.min_fb_current;
    uint8_t original_lock_cycles = configuration.start_cycles;
    uint16_t original_max_fb_errors = configuration.max_fb_errors;
    configuration.start_cycles = 0;
    configuration.max_fb_errors = 0;
    //like "tune", but without its 8-bit wrap-around (min_fb_current is 8 bits: max_tr_current 400 gave 144 A)
    configuration.min_fb_current = configuration.max_tr_current > 255 ? 255 : configuration.max_tr_current;

    //the sweep's current limit (see TUNE_SWEEP_LIMIT_PCT) and the reading that counts as reaching it, in A
    uint32_t limit_dac = (uint32_t)params.max_tr_cl_dac_val * TUNE_SWEEP_LIMIT_PCT / 100;
    if(limit_dac < 1) limit_dac = 1;
    float trip_amps = (float)limit_dac * DAC_VOLTS_PER_STEP * 10.0f * (float)configuration.ct1_ratio /
                      (float)configuration.ct1_burden * TUNE_SWEEP_TRIP_PCT / 100.0f;

    uint8_t status = TUNE_STATUS_COMPLETE;
    reason = TUNE_REASON_NONE;
    uint8_t ended = 0;
    for(uint16_t i = 0; i < points && !ended; i++){
        configuration.start_freq = d->freq[i];
        configure_ZCD_to_PWM();

        float sum = 0;
        uint8_t limit_reached = 0;
        for(uint8_t n = 0; n < samples; n++){
            if(tune_check(handle, &status, &reason)){
                ended = 1;
                break;
            }
            interrupter_oneshotRawNoSoftStart(pw, limit_dac);
            vTaskDelay(delay / portTICK_PERIOD_MS);
            float amps = CT1_Get_Current_f();
            if(amps >= trip_amps){
                //one reading at the limit can be noise: one more pulse at the same frequency decides
                if(tune_check(handle, &status, &reason)){
                    ended = 1;
                    break;
                }
                interrupter_oneshotRawNoSoftStart(pw, limit_dac);
                vTaskDelay(delay / portTICK_PERIOD_MS);
                amps = CT1_Get_Current_f();
                if(amps >= trip_amps){
                    //this point is sent with the reading that reached the limit, then the sweep ends
                    status = TUNE_STATUS_FAILED;
                    reason = TUNE_REASON_CURRENT_LIMIT;
                    limit_reached = 1;
                    sum = amps * (float)samples;
                    break;
                }
            }
            if(amps > 0) sum += amps;
        }
        if(ended) break;

        float tenths = sum / (float)samples * 10.0f + 0.5f;
        d->curr[i] = tenths > 65535.0f ? 65535 : (uint16_t)tenths;

        uint8_t point[9];
        point[0] = 0xFF;
        point[1] = sizeof(point) - 2;
        point[2] = TT_TUNE_POINT;
        tune_put16(&point[3], i);
        tune_put16(&point[5], d->freq[i]);
        tune_put16(&point[7], d->curr[i]);
        if(limit_reached){
            //reason 7 stays even if this point can't be sent (then TT_TUNE_END most likely can't either)
            tune_send(handle, point, sizeof(point));
            ended = 1;
        }else if(!tune_send(handle, point, sizeof(point))){
            status = TUNE_STATUS_FAILED;
            reason = TUNE_REASON_OTHER;
            ended = 1;
        }
    }

    //restore exactly like "tune", before TT_TUNE_END (Teslaterm may set start_freq when it sees the end)
    feedback_error_cnt = 0;
    configuration.start_freq = original_freq;
    configuration.start_cycles = original_lock_cycles;
    configuration.min_fb_current = original_current;
    configuration.max_fb_errors = original_max_fb_errors;
    configure_ZCD_to_PWM();
    was_killed = sysfault.interlock;
    interrupter_init_safe();
    sysfault.interlock = was_killed;

    tune_peak_t peaks[TUNE_PEAKS_MAX];
    uint8_t count = 0;
    if(!ended){
        uint8_t no_current = 0;
        count = tune_find_peaks(d->curr, points, tune_noise_floor(), d->work, peaks, &no_current);
        if(no_current){
            status = TUNE_STATUS_FAILED;
            reason = TUNE_REASON_NO_CURRENT;
            count = 0;
        }
    }
    //a stop key that came after the last check would become the start of the next command line
    uint8_t c;
    while(xStreamBufferReceive(portM->rx, &c, 1, 0) == 1){}
    tune_send_end(handle, status, reason, peaks, count, d->freq);

    vPortFree(d);
    tune_busy = 0;
    return 1;
}

/* [] END OF FILE */
