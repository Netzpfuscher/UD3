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
 * @file tsk_fault.c
 * @brief Fault monitoring task implementation
 *
 * See tsk_fault.h for function documentation.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>

#include "tsk_fault.h"
#include "tsk_midi.h"
#include "alarmevent.h"
#include "cli_basic.h"


/* RTOS includes. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "ZCDtoPWM.h"

xTaskHandle tsk_fault_TaskHandle;
uint8 tsk_fault_initVar = 0u;

#define FAULT_LOOP_SPEED_MS 50
#define FB_ERROR_TIME 1000 / FAULT_LOOP_SPEED_MS


/* ------------------------------------------------------------------------ */
/*
 * Place user included headers, defines and task global data in the
 * below merge region section.
 */
/* `#START USER_INCLUDE SECTION` */
#include "cli_common.h"
#include "telemetry.h"
#include "tsk_priority.h"
#include "tsk_analog.h"
#include "interrupter.h"
#include "qcw.h"

/* `#END` */
/* ------------------------------------------------------------------------ */
/*
 * User defined task-local code that is used to process commands, control
 * operations, and/or generrally do stuff to make the taks do something
 * meaningful.
 */
/* `#START USER_TASK_LOCAL_CODE` */

TimerHandle_t xWD_Timer;

/*
 * watchdog 0 ("link pause"): once a host has sent a keepalive (MIN_ID_WD), link silence for watchdog_timeout pauses the
 * output (interrupter_linkPause: no kill bit, no fault) and the next keepalive resumes it. A terminal that never sends
 * keepalives is never paused. When that host closes its last terminal, what runs stops (WD_sessionEnd). Not in the
 * legacy mode (autostart with an external interrupter): there watchdog 0 does nothing, as it always did. Pause and
 * resume both run in vWD_Timer_Callback (timer task), never at the same time. The external input always stays on.
 * watchdog 1: link silence sets the kill bit, and so does that host closing its last terminal, at once.
 */
static volatile uint8_t WD_armed = 0;       //a keepalive came in since the host session began
static volatile uint8_t WD_linkBack = 0;    //keepalive while paused: the timer task resumes the output
static volatile uint8_t WD_hostLeft = 0;    //watchdog 1, the host closed its last terminal: the timer task sets the kill bit

static uint8_t WD_pauseMode(void){
    return !configuration.watchdog && !(configuration.autostart && configuration.ext_interrupter);
}

static TickType_t WD_period(void){
    TickType_t ticks = configuration.watchdog_timeout / portTICK_PERIOD_MS;
    return ticks ? ticks : 1;
}

SYSFAULT sysfault;
volatile uint8_t charge_blocked = 0;   //set by tsk_analog (charge_timeout), here so that every build links it
uint32_t switch_without_fb = 0;

//comms LED blink (led_com_packet): one one-shot timer runs the on phase, then the off phase of each period
#define LED_COM_IDLE    0
#define LED_COM_LIT     1   //on phase running
#define LED_COM_DARK    2   //off phase running
static TimerHandle_t xLED_com_Timer = NULL;
static volatile uint8_t led_com_phase = LED_COM_IDLE;
static volatile uint8_t led_com_more = 0;  //a packet came in during the running period
static TickType_t led_com_t0 = 0;           //start of the running period: the phases end on its grid, no drift

static TickType_t led_com_until(TickType_t end){   //ticks from now to end, at least 1 (if the timer task was late)
    int32_t d = (int32_t)(TickType_t)(end - xTaskGetTickCount());
    return d < 1 ? 1 : (TickType_t)d;
}

static void led_com_stop(void){           //timer queue full: give up this blink rather than stay lit
    taskENTER_CRITICAL();
    LED_com_Write(LED_OFF);
    led_com_phase = LED_COM_IDLE;
    taskEXIT_CRITICAL();
}

static void vLED_com_Timer_Callback(TimerHandle_t xTimer){
    TickType_t next = 0;
    taskENTER_CRITICAL();
    if(led_com_phase == LED_COM_LIT){
        LED_com_Write(LED_OFF);
        led_com_phase = LED_COM_DARK;
        next = led_com_until(led_com_t0 + pdMS_TO_TICKS(LED_COM_ON_MS + LED_COM_OFF_MS));
    }else if(led_com_more){                //period over, more traffic: the next period follows straight on
        led_com_more = 0;
        LED_com_Write(LED_ON);
        led_com_phase = LED_COM_LIT;
        led_com_t0 += pdMS_TO_TICKS(LED_COM_ON_MS + LED_COM_OFF_MS);
        next = led_com_until(led_com_t0 + pdMS_TO_TICKS(LED_COM_ON_MS));
    }else{
        led_com_phase = LED_COM_IDLE;
    }
    taskEXIT_CRITICAL();
    if(next && xTimerChangePeriod(xTimer, next, 0) != pdPASS) led_com_stop();  //also starts it
}

void led_com_packet(void){
    if(xLED_com_Timer == NULL) return;     //fault task not started yet: the LED is still on from the boot
    uint8_t start = 0;
    taskENTER_CRITICAL();                  //called from the MIN and the USB task, the timer callback runs in a third
    if(led_com_phase == LED_COM_IDLE){
        LED_com_Write(LED_ON);
        led_com_phase = LED_COM_LIT;
        led_com_more = 0;
        led_com_t0 = xTaskGetTickCount();
        start = 1;
    }else{
        led_com_more = 1;
    }
    taskEXIT_CRITICAL();
    if(start && xTimerChangePeriod(xLED_com_Timer, pdMS_TO_TICKS(LED_COM_ON_MS), 0) != pdPASS) led_com_stop();
}


void WD_enable(uint8_t enable){
    if(xWD_Timer!=NULL){
        //xTimerChangePeriod applies a changed watchdog_timeout at once (and starts the timer)
        xTimerChangePeriod(xWD_Timer, WD_period(), 10);
        //watchdog 0: the timer only runs during a host session with keepalives
        if(!enable && !(WD_armed && WD_pauseMode())){
            xTimerStop(xWD_Timer,10);
        }
    } 
}

void WD_reset(){
    if(xWD_Timer==NULL) return;
    WD_armed = 1;
    if(interrupter_linkPaused){
        //the link is back: the timer task resumes the output at once
        WD_linkBack = 1;
        xTimerChangePeriod(xWD_Timer, 1, 0);
    }else if(configuration.watchdog || WD_pauseMode()){
        xTimerStart(xWD_Timer,0);
    }
}

void WD_sessionEnd(uint8_t hostLeft){
    //no link pause any more without new keepalives. A terminal that never sent any stops nothing when it closes
    uint8_t left = hostLeft && WD_armed;
    WD_armed = 0;
    WD_linkBack = 0;
    if(xWD_Timer != NULL && !configuration.watchdog) xTimerStop(xWD_Timer, 0);
    if(!hostLeft){
        WD_hostLeft = 0;
        interrupter_linkEnd();          //kill reset: a paused output doesn't come back by itself
    }else if(left && configuration.watchdog){
        QCW_delete_timer();             //as kill set: no ramp by itself after the kill reset
        WD_hostLeft = 1;
        if(xWD_Timer != NULL) xTimerChangePeriod(xWD_Timer, 1, 10);     //the kill bit, as after the timeout, but now
    }else if(left && WD_pauseMode()){
        interrupter_linkHostLeft();     //what runs stops
    }
}

void WD_reset_from_ISR(){
    if(xWD_Timer!=NULL && configuration.watchdog){
        xTimerStartFromISR(xWD_Timer, NULL);
    }
}

void set_switch_without_fb(uint32_t en){
    switch_without_fb = en ? 0 : 0b10;
}

void handle_UVLO(void) {
    // read the driver voltage
    tt.n.driver_v.value = read_driver_mv();
    
    uint8_t undervoltage = pdFALSE;
    
    if(configuration.uvlo_analog){  //Analog UVLO
        if(tt.n.driver_v.value < configuration.uvlo_analog){
            undervoltage = pdTRUE;   
        }
    }else{  //Digital UVLO
        if(UVLO_Read() == 0){
            undervoltage = pdTRUE;
        }
    }
    
	//UVLO feedback via system_fault (LED2)
	if(undervoltage){
        if(sysfault.uvlo==0){
            alarm_push(ALM_PRIO_CRITICAL, "DRIVER: Undervoltage", ALM_NO_VALUE);
        }
        sysfault.uvlo=1;
    }else{
        sysfault.uvlo=0;
    }
}

uint32_t feedback_error_cnt=0;

void reset_fault(){
    feedback_error_cnt = 0;
    for(uint8_t i=0;i<sizeof(SYSFAULT);i++){
        ((uint8_t*)&sysfault)[i]=0;
    }
}

uint8_t tsk_fault_is_fault(){
    return (system_fault_Control & 0b1) ? pdFALSE : pdTRUE;   
}

void sysflt_set(uint32_t wait){
    system_fault_Control = (switch_without_fb & 0b10);
    if(wait) CyDelayUs(500); //TODO evaluate delay time
}

void sysflt_clr(uint32_t wait){
    system_fault_Control = (switch_without_fb & 0b10) | 0b1;
    if(wait) CyDelayUs(500); //TODO evaluate delay time
}

void handle_FAULT(void) {
	//UVLO feedback via system_fault (LED2)
	uint8_t flag = 1;
    
    for(uint8_t i=0;i<sizeof(SYSFAULT);i++){
        if(((uint8_t*)&sysfault)[i]) flag = 0; //Sysfault is active low
    }
    system_fault_Control = (switch_without_fb & 0b10) | (flag & 0b1);
    
    if(tsk_fault_is_fault()){
        LED_sysfault_Write(LED_ON);
    }else{
        LED_sysfault_Write(LED_OFF);
    }
}



void handle_no_fb(void){
    uint32_t time = ((uint32_t)fb_filter_out * 15625ul)/1000; //ns
    tt.n.fres.value = (5000000ul / time);
    static uint8_t fb_error_timer=FB_ERROR_TIME;
    
    if(no_fb_reg_Read()){
        feedback_error_cnt++;
        fb_error_timer=FB_ERROR_TIME;
    }else{
        fb_error_timer--;
        if(fb_error_timer==0){
            fb_error_timer = 20;
            feedback_error_cnt = 0;
        }
    }
    
    if(configuration.max_fb_errors){
        if(feedback_error_cnt > configuration.max_fb_errors){
            if(sysfault.feedback==0){
                alarm_push(ALM_PRIO_CRITICAL, "FAULT: No Feedback", feedback_error_cnt);
            }
            sysfault.feedback = pdTRUE;          
        }
    }else{
        sysfault.feedback = pdFALSE;   
    }
    
    
    
}

/*
 * Pulses the interrupter skipped because its timer registers failed the check right before the trigger
 * (interrupter_oneshotRaw runs in the pulse ISR and can't push alarms itself). At most one alarm a second, with the
 * number of pulses skipped since the last one.
 */
#define SKIP_REPORT_LOOPS (1000 / FAULT_LOOP_SPEED_MS)
void handle_skipped_pulses(){
    static uint32_t reported = 0;
    static uint32_t wait = 0;
    if(wait){
        wait--;
        return;
    }
    uint32_t skipped = interrupter_skippedPulses;
    if(skipped == reported) return;
    int32_t count = (int32_t)(skipped - reported);
    reported = skipped;
    wait = SKIP_REPORT_LOOPS;
    switch(interrupter_lastSkipReason){
        case INT_SKIP_RANGE:
            alarm_push(ALM_PRIO_CRITICAL, "INT: Pulses skipped, pulse width + offtime too long for the timer", count);
            break;
        case INT_SKIP_READBACK:
            alarm_push(ALM_PRIO_CRITICAL, "INT: Pulses skipped, timer registers read back wrong", count);
            break;
        case INT_SKIP_TOO_LONG:
            alarm_push(ALM_PRIO_CRITICAL, "INT: Pulses skipped, timer set longer than max_tr_pw", count);
            break;
        default:
            alarm_push(ALM_PRIO_CRITICAL, "INT: Pulses skipped by the timer check", count);
            break;
    }
}

void vWD_Timer_Callback(TimerHandle_t xTimer){
    if(WD_linkBack){
        WD_linkBack = 0;
        interrupter_linkResume();
        //watch the link again with the full timeout
        if(configuration.watchdog || (WD_armed && WD_pauseMode())) xTimerChangePeriod(xTimer, WD_period(), 0);
        return;
    }
    if(!configuration.watchdog){
        if(WD_armed && WD_pauseMode()){
            interrupter_linkPause();
            //again after the next timeout without keepalives: a note that came in meanwhile is silenced too
            xTimerReset(xTimer,0);
        }
        return;
    }
    if(sysfault.watchdog==0){
        alarm_push(ALM_PRIO_CRITICAL, WD_hostLeft ? "WD: Host left, kill bit set" : "WD: Watchdog triggered", ALM_NO_VALUE);
    }
    WD_hostLeft = 0;
    sysfault.watchdog = 1;
    interrupter1_control_Control = 0;
    interrupter_kill();
    tsk_midi_kill();
    xTimerChangePeriod(xTimer, WD_period(), 0);     //not just a reset: the period is 1 tick after the host left
}

/* `#END` */
/* ------------------------------------------------------------------------ */
/*
 * This is the main procedure that comprises the task.  Place the code required
 * to preform the desired function within the merge regions of the task procedure
 * to add functionality to the task.
 */
void tsk_fault_TaskProc(void *pvParameters) {
	/*
	 * Add and initialize local variables that are allocated on the Task stack
	 * the the section below.
	 */
	/* `#START TASK_VARIABLES` */

	/* `#END` */

	/*
	 * Add the task initialzation code in the below merge region to be included
	 * in the task.
	 */
	/* `#START TASK_INIT_CODE` */
    
    xWD_Timer = xTimerCreate("WD-Tmr", WD_period(), pdFALSE,(void * ) 0, vWD_Timer_Callback);
    LED_com_Write(LED_OFF);     //on since the boot (main.c); from now on it flashes per received packet
    xLED_com_Timer = xTimerCreate("LED-Tmr", pdMS_TO_TICKS(LED_COM_ON_MS), pdFALSE, (void * ) 0, vLED_com_Timer_Callback);

    WD_enable(configuration.watchdog);
    reset_fault();
    alarm_push(ALM_PRIO_INFO, "TASK: Fault started", ALM_NO_VALUE);
	/* `#END` */
	for (;;) {
		/* `#START TASK_LOOP_CODE` */
        sysfault.eeprom = EEPROM_not_valid();
        
		handle_UVLO();
        handle_FAULT();
        handle_no_fb();
        handle_skipped_pulses();
		/* `#END` */
		vTaskDelay(FAULT_LOOP_SPEED_MS / portTICK_PERIOD_MS);
	}
}
/* ------------------------------------------------------------------------ */
void tsk_fault_Start(void) {
	/*
	 * Insert task global memeory initialization here. Since the OS does not
	 * initialize ANY global memory, execute the initialization here to make
	 * sure that your task data is properly 
	 */
	/* `#START TASK_GLOBAL_INIT` */
    
    

	/* `#END` */

	if (tsk_fault_initVar != 1) {

		/*
	 	* Create the task and then leave. When FreeRTOS starts up the scheduler
	 	* will call the task procedure and start execution of the task.
	 	*/
		xTaskCreate(tsk_fault_TaskProc, "Fault-Svc", STACK_FAULT, NULL, PRIO_FAULT, &tsk_fault_TaskHandle);
		tsk_fault_initVar = 1;
	}
}
/* ------------------------------------------------------------------------ */
/* ======================================================================== */
/* [] END OF FILE */
