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
 * @file tsk_overlay.c
 * @brief Terminal overlay task implementation
 *
 * See tsk_overlay.h for function documentation.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>
#include <stdlib.h>

#include "tsk_overlay.h"
#include "tsk_fault.h"
#include "alarmevent.h"

/* RTOS includes. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "helper/teslaterm.h"
#include "tasks/tsk_priority.h"
#include "tasks/tsk_cli.h"
#include "tsk_min.h"
#include "tsk_min_signals.h"
#include "tsk_min_telemetry.h"
#include "tsk_min_vms.h"

/* ------------------------------------------------------------------------ */
/*
 * Place user included headers, defines and task global data in the
 * below merge region section.
 */
/* `#START USER_INCLUDE SECTION` */
#include "cli_common.h"
#include "telemetry.h"
#include "synthmon.h"
#include "tsk_analog.h"
#include "tsk_cli.h"
#include <project.h>
#include "helper/printf.h"
#include "ZCDtoPWM.h"
#include "TTerm.h"
#include "SignalGenerator.h"
#include "interrupter.h"



/* `#END` */
/* ------------------------------------------------------------------------ */
/*
 * User defined task-local code that is used to process commands, control
 * operations, and/or generrally do stuff to make the taks do something
 * meaningful.
 */
/* `#START USER_TASK_LOCAL_CODE` */
uint8_t chart;

TELEMETRY tt;

void init_telemetry(){
    
    tt.n.i2t_i.name = "Fuse";
    tt.n.i2t_i.value = 0;
    tt.n.i2t_i.min = 0;
    tt.n.i2t_i.max = 100;
    tt.n.i2t_i.offset = 0;
    tt.n.i2t_i.unit = TT_UNIT_PERCENT;
    tt.n.i2t_i.divider = 1;
    tt.n.i2t_i.high_res = pdFALSE;
    tt.n.i2t_i.resend_time = TT_FAST;
    tt.n.i2t_i.chart = TT_NO_TELEMETRY;
    tt.n.i2t_i.gauge = TT_NO_TELEMETRY;

    tt.n.grid_i.name = "Grid_I";
    tt.n.grid_i.value = 0;
    tt.n.grid_i.min = 0;
    tt.n.grid_i.max = 100;
    tt.n.grid_i.offset = 0;
    tt.n.grid_i.unit = TT_UNIT_A;
    tt.n.grid_i.divider = 10;
    tt.n.grid_i.high_res = pdTRUE;  /* divider 10: only the 32-bit gauge config carries it */
    tt.n.grid_i.resend_time = TT_FAST;
    tt.n.grid_i.chart = TT_NO_TELEMETRY;
    tt.n.grid_i.gauge = TT_NO_TELEMETRY;
    
    tt.n.fres.name = "Fres";
    tt.n.fres.value = 0;
    tt.n.fres.min = 0;
    tt.n.fres.max = 500;
    tt.n.fres.offset = 0;
    tt.n.fres.unit = TT_UNIT_kHz;   /* value in 0.1 kHz (tsk_fault.c handle_no_fb) */
    tt.n.fres.divider = 10;
    tt.n.fres.high_res = pdTRUE;
    tt.n.fres.resend_time = TT_SLOW;
    tt.n.fres.chart = TT_NO_TELEMETRY;
    tt.n.fres.gauge = TT_NO_TELEMETRY;
     
    tt.n.driver_v.name = "Driver_Voltage";
    tt.n.driver_v.value = 0;
    tt.n.driver_v.min = 0;
    tt.n.driver_v.max = 30;
    tt.n.driver_v.offset = 0;
    tt.n.driver_v.unit = TT_UNIT_V;
    tt.n.driver_v.divider = 1000;
    tt.n.driver_v.high_res = pdTRUE;
    tt.n.driver_v.resend_time = TT_SLOW;
    tt.n.driver_v.chart = TT_NO_TELEMETRY;
    tt.n.driver_v.gauge = TT_NO_TELEMETRY;
    
    tt.n.bus_status.name = "Bus_State";
    tt.n.bus_status.value = 0;
    tt.n.bus_status.min = 0;
    tt.n.bus_status.max = 7;
    tt.n.bus_status.offset = 0;
    tt.n.bus_status.unit = TT_UNIT_NONE;
    tt.n.bus_status.divider = 1;
    tt.n.bus_status.high_res = pdFALSE;
    tt.n.bus_status.resend_time =TT_SLOW;
    tt.n.bus_status.chart = TT_NO_TELEMETRY;
    tt.n.bus_status.gauge = TT_NO_TELEMETRY;
    
    tt.n.batt_v.name = "Voltage2";
    tt.n.batt_v.value = 0;
    tt.n.batt_v.min = 0;
    tt.n.batt_v.offset = 0;
    tt.n.batt_v.unit = TT_UNIT_V;
    tt.n.batt_v.divider = 1;
    tt.n.batt_v.high_res = pdFALSE;
    tt.n.batt_v.resend_time = TT_FAST;
    tt.n.batt_v.chart = TT_NO_TELEMETRY;
    tt.n.batt_v.gauge = TT_NO_TELEMETRY;
    
    tt.n.primary_i.name = "Primary";
    tt.n.primary_i.value = 0;
    tt.n.primary_i.min = 0;
    tt.n.primary_i.offset = 0;
    tt.n.primary_i.unit = TT_UNIT_A;
    tt.n.primary_i.divider = 1;
    tt.n.primary_i.high_res = pdFALSE;
    tt.n.primary_i.resend_time = TT_FAST;
    tt.n.primary_i.chart = 2;
    tt.n.primary_i.gauge = 4;
    
    tt.n.midi_voices.name = "Voices";
    tt.n.midi_voices.value = 0;
    tt.n.midi_voices.min = 0;
    tt.n.midi_voices.max = 4;
    tt.n.midi_voices.offset = 0;
    tt.n.midi_voices.unit = TT_UNIT_NONE;
    tt.n.midi_voices.divider = 1;
    tt.n.midi_voices.high_res = pdFALSE;
    tt.n.midi_voices.resend_time = TT_FAST;
    tt.n.midi_voices.chart = TT_NO_TELEMETRY;
    tt.n.midi_voices.gauge = 5;
    
    tt.n.bus_v.name = "Voltage";
    tt.n.bus_v.value = 0;
    tt.n.bus_v.min = 0;
    tt.n.bus_v.offset = 0;
    tt.n.bus_v.unit = TT_UNIT_V;
    tt.n.bus_v.divider = 1;
    tt.n.bus_v.high_res = pdFALSE;
    tt.n.bus_v.resend_time = TT_FAST;
    tt.n.bus_v.chart = 0;
    tt.n.bus_v.gauge = 0;
    
    tt.n.temp1.name = "Temp1";
    tt.n.temp1.value = 0;
    tt.n.temp1.min = 0;
    tt.n.temp1.offset = 0;
    tt.n.temp1.unit = TT_UNIT_C;
    tt.n.temp1.divider = 10;
    tt.n.temp1.high_res = pdTRUE;
    tt.n.temp1.resend_time = TT_SLOW;
    tt.n.temp1.chart = 1;
    tt.n.temp1.gauge = 1;
    
    tt.n.temp2.name = "Temp2";
    tt.n.temp2.value = 0;
    tt.n.temp2.min = 0;
    tt.n.temp2.offset = 0;
    tt.n.temp2.unit = TT_UNIT_C;
    tt.n.temp2.divider = 10;
    tt.n.temp2.high_res = pdTRUE;
    tt.n.temp2.resend_time = TT_SLOW;
    tt.n.temp2.chart = TT_NO_TELEMETRY;
    tt.n.temp2.gauge = TT_NO_TELEMETRY;
       
    tt.n.batt_i.name = "Current";
    tt.n.batt_i.value = 0;
    tt.n.batt_i.min = 0;
    tt.n.batt_i.offset = 0;
    tt.n.batt_i.unit = TT_UNIT_A;
    tt.n.batt_i.divider = 10;
    tt.n.batt_i.high_res = pdTRUE;
    tt.n.batt_i.resend_time = TT_FAST;
    tt.n.batt_i.chart = TT_NO_TELEMETRY;
    tt.n.batt_i.gauge = 3;
        
    tt.n.avg_power.name = "Power";
    tt.n.avg_power.value = 0;
    tt.n.avg_power.min = 0;
    tt.n.avg_power.offset = 0;
    tt.n.avg_power.unit = TT_UNIT_kW;
    tt.n.avg_power.divider = 1000;
    tt.n.avg_power.high_res = pdTRUE;
    tt.n.avg_power.resend_time = TT_FAST;
    tt.n.avg_power.chart = 3;
    tt.n.avg_power.gauge = 2;
    
    tt.n.tx_datarate.name = "TX_Datarate";
    tt.n.tx_datarate.value = 0;
    tt.n.tx_datarate.min = 0;
    tt.n.tx_datarate.max = 57600;
    tt.n.tx_datarate.offset = 0;
    tt.n.tx_datarate.unit = TT_UNIT_NONE;
    tt.n.tx_datarate.divider = 1;
    tt.n.tx_datarate.high_res = pdTRUE;
    tt.n.tx_datarate.resend_time = TT_FAST;
    tt.n.tx_datarate.chart = TT_NO_TELEMETRY;
    tt.n.tx_datarate.gauge = TT_NO_TELEMETRY;
    
    tt.n.rx_datarate.name = "RX_Datarate";
    tt.n.rx_datarate.value = 0;
    tt.n.rx_datarate.min = 0;
    tt.n.rx_datarate.max = 57600;
    tt.n.rx_datarate.offset = 0;
    tt.n.rx_datarate.unit = TT_UNIT_NONE;
    tt.n.rx_datarate.divider = 1;
    tt.n.rx_datarate.high_res = pdTRUE;
    tt.n.rx_datarate.resend_time = TT_FAST;
    tt.n.rx_datarate.chart = TT_NO_TELEMETRY;
    tt.n.rx_datarate.gauge = TT_NO_TELEMETRY;
    
    tt.n.dutycycle.name = "Dutycycle";
    tt.n.dutycycle.value = 0;
    tt.n.dutycycle.min = 0;
    tt.n.dutycycle.max = 100;
    tt.n.dutycycle.offset = 0;
    tt.n.dutycycle.unit = TT_UNIT_PERCENT;
    tt.n.dutycycle.divider = 10;
    tt.n.dutycycle.high_res = pdTRUE;
    tt.n.dutycycle.resend_time = TT_FAST;
    tt.n.dutycycle.chart = TT_NO_TELEMETRY;
    tt.n.dutycycle.gauge = 6;

    tt.n.grid_scale.name = "Grid_scale";
    tt.n.grid_scale.value = 0;
    tt.n.grid_scale.min = 0;
    tt.n.grid_scale.max = 100;
    tt.n.grid_scale.offset = 0;
    tt.n.grid_scale.unit = TT_UNIT_PERCENT;
    tt.n.grid_scale.divider = 10;
    tt.n.grid_scale.high_res = pdTRUE;
    tt.n.grid_scale.resend_time = TT_FAST;
    tt.n.grid_scale.chart = TT_NO_TELEMETRY;
    tt.n.grid_scale.gauge = TT_NO_TELEMETRY;

    tt.n.primary_rms.name = "Primary_RMS";
    tt.n.primary_rms.value = 0;
    tt.n.primary_rms.min = 0;
    tt.n.primary_rms.offset = 0;
    tt.n.primary_rms.unit = TT_UNIT_A;
    tt.n.primary_rms.divider = 10;
    tt.n.primary_rms.high_res = pdTRUE;
    tt.n.primary_rms.resend_time = TT_FAST;
    tt.n.primary_rms.chart = TT_NO_TELEMETRY;
    tt.n.primary_rms.gauge = TT_NO_TELEMETRY;
    
    recalc_telemetry_limits();
    
}

/**
 * @brief Store the current gauge/chart layout in the persistent config
 *
 * Values are stored as 1..N_TELE (telemetry index + 1), 0 for an empty slot.
 * This is called after a telemetry command changes the live layout; the
 * normal eeprom save command then persists the values.
 */
void telemetry_layout_capture(void){
    for(uint8_t slot = 0; slot < N_GAUGES; slot++){
        uint8_t value = 0;
        for(uint8_t i = 0; i < N_TELE; i++){
            if(tt.a[i].gauge == slot){
                value = i + 1;
                break;
            }
        }
        configuration.telemetry_gauge[slot] = value;
    }
    for(uint8_t slot = 0; slot < N_CHARTS; slot++){
        uint8_t value = 0;
        for(uint8_t i = 0; i < N_TELE; i++){
            if(tt.a[i].chart == slot){
                value = i + 1;
                break;
            }
        }
        configuration.telemetry_chart[slot] = value;
    }
}

/**
 * @brief Apply the saved gauge/chart layout after init_telemetry()
 *
 * 0xFF means the slot was never configured and keeps its built-in default.
 * 0 clears the slot, and 1..N_TELE assigns telemetry item (value - 1).
 */
void telemetry_layout_apply(void){
    for(uint8_t slot = 0; slot < N_GAUGES; slot++){
        uint8_t value = configuration.telemetry_gauge[slot];
        if(value == TELEMETRY_LAYOUT_DEFAULT) continue;
        for(uint8_t i = 0; i < N_TELE; i++){
            if(tt.a[i].gauge == slot) tt.a[i].gauge = TT_NO_TELEMETRY;
        }
        if(value >= 1 && value <= N_TELE){
            tt.a[value - 1].gauge = slot;
        }
    }
    for(uint8_t slot = 0; slot < N_CHARTS; slot++){
        uint8_t value = configuration.telemetry_chart[slot];
        if(value == TELEMETRY_LAYOUT_DEFAULT) continue;
        for(uint8_t i = 0; i < N_TELE; i++){
            if(tt.a[i].chart == slot) tt.a[i].chart = TT_NO_TELEMETRY;
        }
        if(value >= 1 && value <= N_TELE){
            tt.a[value - 1].chart = slot;
        }
    }
}

void recalc_telemetry_limits(){
    tt.n.batt_v.max = configuration.r_top / 1000;
    tt.n.primary_i.max = ((5000ul * configuration.ct1_ratio) / configuration.ct1_burden)/100;
    tt.n.primary_rms.max = tt.n.primary_i.max;
    tt.n.bus_v.max = configuration.r_top / 1000;
    tt.n.temp1.max = configuration.temp1_max;
    tt.n.temp2.max = configuration.temp2_max;
    uint16_t max_current;
    if(configuration.ct2_type==CT2_TYPE_CURRENT){
        max_current = (configuration.ct2_ratio * 50) / configuration.ct2_burden;
    } else {
        uint32_t max_relative = 5000 - configuration.ct2_offset;
        uint32_t reference_relative = configuration.ct2_voltage - configuration.ct2_offset;
        max_current = max_relative * configuration.ct2_current / (reference_relative * 10);
    }
    tt.n.batt_i.max = max_current;
    tt.n.avg_power.max = ((configuration.r_top / 1000) * max_current) / tt.n.avg_power.divider;
    tt.n.dutycycle.max = configuration.max_tr_duty/10;
    tt.n.grid_i.max = configuration.grid_fuse ? configuration.grid_fuse : 100;
    tt.n.grid_scale.max = 1000;
    min_telemetry_refresh_tt_ranges();
}


void tsk_overlay_chart_stop(){
    chart=0;
}
void tsk_overlay_chart_start(){
    chart=1;
}

void show_overlay_100ms(TERMINAL_HANDLE * handle){

    if(portM->term_mode == PORT_TERM_VT100){
        TERM_sendVT100Code(handle, _VT100_CURSOR_SAVE_POSITION,0);
    	TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE,0);

    	uint8_t row_pos = 1;
    	uint8_t col_pos = 90;
    	TERM_Box(handle, row_pos, col_pos, row_pos + 11, col_pos + 25);
    	TERM_setCursorPos(handle, row_pos + 1, col_pos + 1);
    	ttprintf("Bus Voltage:       %4iV", tt.n.bus_v.value);

    	TERM_setCursorPos(handle, row_pos + 2, col_pos + 1);
    	ttprintf("Battery Voltage:   %4iV", tt.n.batt_v.value);

    	TERM_setCursorPos(handle, row_pos + 3, col_pos + 1);
    	ttprintf("Temp 1:          %4i.%i *C", tt.n.temp1.value/10, tt.n.temp1.value%10);

    	TERM_setCursorPos(handle, row_pos + 4, col_pos + 1);
    	ttprintf("Temp 2:          %4i.%i *C", tt.n.temp2.value/10, tt.n.temp2.value%10);

    	TERM_setCursorPos(handle, row_pos + 5, col_pos + 1);
        ttprintf("Bus status: ");

    	switch (tt.n.bus_status.value) {
    	case BUS_READY:
            ttprintf("       Ready");
    		break;
    	case BUS_CHARGING:
            ttprintf("    Charging");
    		break;
    	case BUS_OFF:
            ttprintf("         OFF");
    		break;
        case BUS_BATT_UV_FLT:
            ttprintf("  Battery UV");
    		break;
        case BUS_TEMP1_FAULT:
            ttprintf("  Temp fault");
    		break;
    	}

    	TERM_setCursorPos(handle, row_pos + 6, col_pos + 1);
    	ttprintf("Average power:     %4iW", tt.n.avg_power.value);

    	TERM_setCursorPos(handle, row_pos + 7, col_pos + 1);
    	ttprintf("Average Current: %4i.%iA", tt.n.batt_i.value / 10, tt.n.batt_i.value % 10);

    	TERM_setCursorPos(handle, row_pos + 8, col_pos + 1);
    	ttprintf("Primary Current:   %4iA", tt.n.primary_i.value);
        
        TERM_setCursorPos(handle, row_pos + 9, col_pos + 1);
    	ttprintf("MIDI voices:         %1i/4", tt.n.midi_voices.value);
        
        TERM_setCursorPos(handle, row_pos + 10, col_pos + 1);
        if(tt.n.fres.value==-1){
            ttprintf("Fres:        no feedback");
        }else{
    	    ttprintf("Fres:          %4i.%ikHz", tt.n.fres.value / 10, tt.n.fres.value % 10);
        }

    	TERM_sendVT100Code(handle, _VT100_CURSOR_RESTORE_POSITION,0);
    	TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE,0);
        
    
    }else{
        for(uint32_t i = 0;i<N_TELE;i++){
            /* The dedicated MIN telemetry stream carries all registered values. */
            if(min_telemetry_stream_enabled()) break;
            if(tt.a[i].resend_time == TT_FAST){
                if(tt.a[i].gauge!=TT_NO_TELEMETRY){
                    if(tt.a[i].high_res){
                        send_gauge32(tt.a[i].gauge, tt.a[i].value, handle);
                    }else{
                        send_gauge(tt.a[i].gauge, tt.a[i].value, handle);
                    }
                }
                if(tt.a[i].chart!=TT_NO_TELEMETRY && chart){
                    if(tt.a[i].high_res){
                        send_chart32(tt.a[i].chart, tt.a[i].value, handle);
                    }else{
                        send_chart(tt.a[i].chart, tt.a[i].value, handle);
                    }
                }
            }
        }
        

        if(portM->term_send_alarms){
             ALARMS temp;
            if(alarm_pop(&temp)==pdPASS){
                send_event(&temp,handle);
                alarm_free(&temp);
            }
        }
        if(chart){
            send_chart_draw(handle);
        }
    }
	
}

void show_overlay_400ms(TERMINAL_HANDLE * handle) {
    if(portM->term_mode == PORT_TERM_TT){
        for(uint32_t i = 0;i<N_TELE;i++){
            /* The dedicated MIN telemetry stream carries all registered values. */
            if(min_telemetry_stream_enabled()) break;
            if(tt.a[i].resend_time == TT_SLOW){
                if(tt.a[i].gauge!=TT_NO_TELEMETRY){
                    if(tt.a[i].high_res){
                        send_gauge32(tt.a[i].gauge, tt.a[i].value, handle);
                    }else{
                        send_gauge(tt.a[i].gauge, tt.a[i].value, handle);
                    }
                }
                if(tt.a[i].chart!=TT_NO_TELEMETRY && chart){
                    if(tt.a[i].high_res){
                        send_chart32(tt.a[i].chart, tt.a[i].value, handle);
                    } else {
                        send_chart(tt.a[i].chart, tt.a[i].value, handle);
                    }
                }
            }
        }

        if(portM->term_mode!=PORT_TERM_MQTT){
            send_status(tt.n.bus_status.value!=BUS_OFF,
                        param.synth == SYNTH_TR && !interrupter_linkPaused,  //paused for link silence: no TR now
                        configuration.ps_scheme!=AC_NO_RELAY_BUS_SCHEME,
                        (tsk_fault_is_fault()) ? 1 : 0,
                        handle);
        }
    }
}

void calculate_datarate(){
    static uint32 last_rx=0;
    static uint32 last_tx=0;
  
    tt.n.rx_datarate.value = ((uart_bytes_rx-last_rx)*10)/4;
    tt.n.tx_datarate.value = ((uart_bytes_tx-last_tx)*10)/4;
    
    last_rx=uart_bytes_rx;
    last_tx=uart_bytes_tx;
}


/* `#END` */
/* ------------------------------------------------------------------------ */
/*
 * This is the main procedure that comprises the task.  Place the code required
 * to preform the desired function within the merge regions of the task procedure
 * to add functionality to the task.
 */
void tsk_overlay_TaskProc(void *pvParameters) {
	/*
	 * Add and initialize local variables that are allocated on the Task stack
	 * the the section below.
	 */
	/* `#START TASK_VARIABLES` */
    
    uint8_t cnt=0;
    
    TERMINAL_HANDLE * handle = pvParameters;

	/* `#END` */

	/*
	 * Add the task initialzation code in the below merge region to be included
	 * in the task.
	 */
	/* `#START TASK_INIT_CODE` */

	/* `#END` */
    switch(portM->term_mode){
        case PORT_TERM_TT:
            alarm_push(ALM_PRIO_INFO, "TASK: Overlay started TT", portM->num);
        break;
        case PORT_TERM_MQTT:
            alarm_push(ALM_PRIO_INFO, "TASK: Overlay started MQTT", portM->num);
        break;
        case PORT_TERM_VT100:
            alarm_push(ALM_PRIO_INFO, "TASK: Overlay started VT100", ALM_NO_VALUE);
        break; 
    }

	    
    for (;;) {
		/* `#START TASK_LOOP_CODE` */
        xSemaphoreTake(portM->term_block, portMAX_DELAY);
        min_signals_service();
        min_telemetry_service();
        min_vms_readback_service();
        show_overlay_100ms(handle);
        if(cnt<3){
            cnt++;
        }else{
            cnt=0;
            calculate_datarate();
            show_overlay_400ms(handle);
        }
        
        
        
        xSemaphoreGive(portM->term_block);
        
		/* `#END` */
        if(portM->term_mode==PORT_TERM_VT100){
		    vTaskDelay(500 / portTICK_PERIOD_MS);
        }else{
            vTaskDelay(100 / portTICK_PERIOD_MS);
        }
	}
}

/*****************************************************************************
* Helper function for spawning the overlay task
******************************************************************************/
void start_overlay_task(TERMINAL_HANDLE * handle){
    

    if (portM->telemetry_handle == NULL) {
        switch(portM->type){
        case PORT_TYPE_SERIAL:
        	xTaskCreate(tsk_overlay_TaskProc, "Overl_S", STACK_OVERLAY, handle, PRIO_OVERLAY, &portM->telemetry_handle);
        break;
        case PORT_TYPE_USB:
    		xTaskCreate(tsk_overlay_TaskProc, "Overl_U", STACK_OVERLAY, handle, PRIO_OVERLAY, &portM->telemetry_handle);
        break;
        case PORT_TYPE_MIN:
        	xTaskCreate(tsk_overlay_TaskProc, "Overl_M", STACK_OVERLAY, handle, PRIO_OVERLAY, &portM->telemetry_handle);
        break;
        }    
    }
}


/*****************************************************************************
* Helper function for killing the overlay task
******************************************************************************/
void stop_overlay_task(TERMINAL_HANDLE * handle){
    if (portM->telemetry_handle != NULL) {
        vTaskDelete(portM->telemetry_handle);
    	portM->telemetry_handle = NULL;
    }
}

void send_chart_config_for(TELE * chart, TERMINAL_HANDLE * handle){
    if(chart->high_res){
        send_chart_config32(chart->chart, chart->min, chart->max, chart->offset, chart->divider, chart->unit, chart->name, handle);
    }else{
        send_chart_config(chart->chart, chart->min, chart->max, chart->offset, chart->unit, chart->name, handle);
    }
}

void send_gauge_config_for(TELE * gauge, TERMINAL_HANDLE * handle){
    if(gauge->high_res){
        send_gauge_config32(gauge->gauge, gauge->min, gauge->max, gauge->divider, gauge->name, handle);
    }else{
        send_gauge_config(gauge->gauge, gauge->min, gauge->max, gauge->name, handle);
    }
}

/*****************************************************************************
* Initializes the teslaterm telemetry
* Spawns the overlay task for telemetry stream generation
******************************************************************************/
void init_tt(uint8_t with_chart, TERMINAL_HANDLE * handle){
    
    for(uint32_t i = 0;i<N_TELE;i++){
        if(tt.a[i].gauge!=TT_NO_TELEMETRY){
            send_gauge_config_for(tt.a + i, handle);
        }
        if(tt.a[i].chart!=TT_NO_TELEMETRY && with_chart){
            send_chart_config_for(tt.a + i, handle);
        }
    }

    start_overlay_task(handle);
}

/*****************************************************************************
* 
******************************************************************************/
uint8_t CMD_status(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: status [start|stop]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
	
    port_str * ptr = handle->port;
    
	if(strcmp(args[0], "start") == 0){
        ptr->term_mode = PORT_TERM_VT100;
		start_overlay_task(handle);
        return TERM_CMD_EXIT_SUCCESS;
	}
	if(strcmp(args[0], "stop") == 0){
		stop_overlay_task(handle);
        return TERM_CMD_EXIT_SUCCESS;
	}
    return TERM_CMD_EXIT_SUCCESS;
}

uint8_t CMD_tterm(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){
    if(argCount==0 || strcmp(args[0], "-?") == 0){
        ttprintf("Usage: tterm [start|stop|mqtt|notelemetry]\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    }
    port_str * ptr = handle->port;
    ptr->term_send_alarms = false;
    
    if(argCount>1){
            if(strcmp(args[1], "alarm") == 0){
            ptr->term_send_alarms = true;
            }
        }
	if(strcmp(args[0], "start") == 0){
        ptr->term_mode = PORT_TERM_TT;
        init_tt(pdTRUE,handle);
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(strcmp(args[0], "mqtt") == 0){
        ptr->term_mode = PORT_TERM_MQTT;
        ptr->term_send_alarms = true;
        init_tt(pdFALSE,handle);
        return TERM_CMD_EXIT_SUCCESS;
    }
    if(strcmp(args[0], "notelemetry") == 0){
        ptr->term_mode = PORT_TERM_TT;
        stop_overlay_task(handle);
        return TERM_CMD_EXIT_SUCCESS;
    }
	if(strcmp(args[0], "stop") == 0){
        ptr->term_mode = PORT_TERM_VT100;
        stop_overlay_task(handle);
        return TERM_CMD_EXIT_SUCCESS;
	} 
    return TERM_CMD_EXIT_SUCCESS;
}


uint8_t CMD_telemetry(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args){ 
    
    
    if(argCount==0){
        return CMD_telemetry_main(handle, 0, NULL);
    }
    if(strcmp(args[0], "-?") == 0){
        ttprintf(   "Usage: telemetry\r\n"
                    "       telemetry list\r\n"
                    "       telemetry ls\r\n"
                    "       telemetry gauge n [name]\r\n"
                    "       telemetry chart n [name]\r\n"
                    "\r\nWithout arguments, opens the interactive telemetry editor.\r\n");
        return TERM_CMD_EXIT_SUCCESS;
    } 
    
    if(strcmp(args[0], "list") == 0){
        for(int i=0;i<N_GAUGES;i++){
            int cnt=-1;
            for(uint8_t w=0;w<N_TELE;w++){
                if(i==tt.a[w].gauge){
                    cnt=w;
                    break;
                }
            }
            if(cnt==TT_NO_TELEMETRY){
                ttprintf("Gauge %i: none\r\n",i);
            }else{
                if(tt.a[cnt].high_res && tt.a[cnt].divider > 1){
                    ttprintf("Gauge %i: %s = %.2f %s\r\n",i,tt.a[cnt].name,(float)tt.a[cnt].value/(float)tt.a[cnt].divider,units[tt.a[cnt].unit]);
                }else{
                    ttprintf("Gauge %i: %s = %i %s\r\n",i,tt.a[cnt].name,tt.a[cnt].value,units[tt.a[cnt].unit]);
                }
            }
        }
        for(int i=0;i<N_CHARTS;i++){
            int cnt=-1;
            for(uint8_t w=0;w<N_TELE;w++){
                if(i==tt.a[w].chart){
                    cnt=w;
                    break;
                }
            }
            if(cnt==TT_NO_TELEMETRY){
                ttprintf("Chart %i: none\r\n",i);
            }else{
                if(tt.a[cnt].high_res && tt.a[cnt].divider > 1){
                    ttprintf("Chart %i: %s = %.2f %s\r\n",i,tt.a[cnt].name,(float)tt.a[cnt].value/(float)tt.a[cnt].divider,units[tt.a[cnt].unit]);
                }else{
                    ttprintf("Chart %i: %s = %i %s\r\n",i,tt.a[cnt].name,tt.a[cnt].value,units[tt.a[cnt].unit]);
                }
            }
        }
        return TERM_CMD_EXIT_SUCCESS;
        
    } else if(strcmp(args[0], "gauge") == 0 && argCount == 3){
        int n = atoi(args[1]);
        if(n>=N_GAUGES || n<0){
            ttprintf("Gauge number must be between 0 and 6\r\n");
            return 0;
        }
        if(strcmp(args[2],"none")==0){
            for(uint8_t w=0;w<N_TELE;w++){
                if(n==tt.a[w].gauge){
                    tt.a[w].gauge=TT_NO_TELEMETRY;
                }
            }
            send_gauge_config(n,0,0,"none",handle);
            telemetry_layout_capture();
            ttprintf("OK\r\n");
            return TERM_CMD_EXIT_SUCCESS;
        }
        
        
        int cnt=-1;
        for(uint8_t w=0;w<N_TELE;w++){
            if(strcmp(args[2],tt.a[w].name)==0){
                for(uint8_t i=0;i<N_TELE;i++){
                    if(n==tt.a[i].gauge)tt.a[i].gauge=TT_NO_TELEMETRY;
                }
                cnt=w;
                break;
            }
        }
        if(cnt==TT_NO_TELEMETRY){
            ttprintf("Telemetry name not found\r\n"); 
        }else{
            tt.a[cnt].gauge = n;
            telemetry_layout_capture();
            ttprintf("OK\r\n");
            send_gauge_config_for(tt.a + cnt, handle);
        }
        return TERM_CMD_EXIT_SUCCESS;

    } else if (strcmp(args[0], "chart") == 0 && argCount == 3) {
        int8_t n = atoi(args[1]);
        if(n>=N_CHARTS || n<0){
            ttprintf("Chart number must be between 0 and 3\r\n");
            return TERM_CMD_EXIT_SUCCESS;
        }
        if(strcmp(args[2],"none")==0){
            for(uint8_t w=0;w<N_TELE;w++){
                if(n==tt.a[w].chart){
                    tt.a[w].chart=TT_NO_TELEMETRY;
                }
            }
            send_chart_config(n,0,0,0,TT_UNIT_NONE,"none",handle);
            telemetry_layout_capture();
            ttprintf("OK\r\n");
            return TERM_CMD_EXIT_SUCCESS;
        }
        int cnt=-1;
        for(uint8_t w=0;w<N_TELE;w++){
            if(strcmp(args[2],tt.a[w].name)==0){
                for(uint8_t i=0;i<N_TELE;i++){
                    if(n==tt.a[i].chart)tt.a[i].chart=TT_NO_TELEMETRY;
                }
                cnt=w;
                break;
            }
        }
        if(cnt==TT_NO_TELEMETRY){
            ttprintf("Telemetry name not found\r\n");
        }else{
            tt.a[cnt].chart = n;
            telemetry_layout_capture();
            ttprintf("OK\r\n");
            send_chart_config_for(tt.a + cnt, handle);
        }
        return TERM_CMD_EXIT_SUCCESS;

    } else if (strcmp(args[0], "ls") == 0) {
        for(uint8_t w=0;w<N_TELE;w++){
            ttprintf("%i: %s\r\n", w+1, tt.a[w].name);
        }
        return TERM_CMD_EXIT_SUCCESS;
    }
    return TERM_CMD_EXIT_SUCCESS;
}
