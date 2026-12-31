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
 * @file tsk_thermistor.c
 * @brief Temperature monitoring and fan control task implementation
 *
 * See tsk_thermistor.h for function documentation.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>
#include <math.h>

#include "tsk_thermistor.h"
#include "tsk_fault.h"
#include "alarmevent.h"
#include "helper/FastPID.h"

/* RTOS includes. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

xTaskHandle tsk_thermistor_TaskHandle;
uint8 tsk_thermistor_initVar = 0u;

FastPID pid_temp;

SemaphoreHandle_t adc_sem;

enum fan_mode{
    FAN_NORMAL = 0,
    FAN_TEMP1_TEMP2 = 1,
    FAN_NOT_USED = 2,
    FAN_TEMP2_RELAY3 = 3,
    FAN_TEMP2_RELAY4 = 4,
};

typedef struct{
    uint16_t fault1_cnt;
    uint16_t fault2_cnt;
}TEMP_FAULT;

#define THERM_1 0
#define THERM_2 1
#define THERM_GND 2

/* ------------------------------------------------------------------------ */
/*
 * Place user included headers, defines and task global data in the
 * below merge region section.
 */
/* `#START USER_INCLUDE SECTION` */
#include "tsk_analog.h"
#include "cli_common.h"
#include "telemetry.h"
#include "tsk_priority.h"

#define THERM_DAC_VAL 23

#define TEMP1_FAULT 0x00FF
#define TEMP2_FAULT 0xFF00

#define TEMP_FAULT_LOW -32640

#define TEMP_FAULT_COUNTER_MAX 5

#define TEMP_TABLE_SIZE 32

//temperature *128
int16_t count_temp_table[TEMP_TABLE_SIZE];

void calc_table_128(int16_t t_table[], uint8_t bits, uint16_t table_size, uint32_t B, uint32_t RN, uint16_t meas_curr_uA){
	
	int32_t max_cnt = 1 << bits;
	uint32_t steps =  max_cnt / table_size;

	float meas_current = meas_curr_uA * 1e-6;

	float u_ref_mv = 5.0;
	float r_cnt;
	float temp_cnt;
	

	int32_t i;
	uint16_t w=0;
	for(i=0;i<=max_cnt && w < table_size;i+=steps, ++w){
		if(i>0){
			r_cnt = u_ref_mv / max_cnt * i / meas_current;
		}else{
			r_cnt = 0;
		}
		
		temp_cnt = (298.15/(1-(log(((float)RN/r_cnt))*(298.15/(float)B))))-273.15; 
		temp_cnt *= 128;
		
		t_table[w] = temp_cnt;
	}
}


/* `#END` */
/* ------------------------------------------------------------------------ */
/*
 * User defined task-local code that is used to process commands, control
 * operations, and/or generrally do stuff to make the taks do something
 * meaningful.
 */
/* `#START USER_TASK_LOCAL_CODE` */

void initialize_thermistor(void) {
	IDAC_therm_Start();
	ADC_therm_Start();
    Therm_Mux_Start();
	temp_pwm_Start();
}

int32_t get_temp_128(int32_t counts) {
	uint16_t counts_div = counts / 128;
	if (counts_div == TEMP_TABLE_SIZE-1){
		return TEMP_FAULT_LOW;
    }
	uint32_t counts_window = counts_div * 128;

	return count_temp_table[counts_div] - (((int32_t)(count_temp_table[counts_div] - count_temp_table[counts_div+1]) * ((uint32_t)counts - counts_window)) / 128);

}

int32_t get_temp_counts(uint8_t channel){
    Therm_Mux_Select(channel);
    vTaskDelay(50);     // DS: this used to delay just 20 ticks which wasn't long enough on my board.
                        // The temps were all off by 10 degrees or so.  Once I changed this to 50 the 
                        // temps were all within a degree of where they should be.
    ADC_therm_StartConvert();
    vTaskDelay(50);
    int16_t temp = ADC_therm_GetResult16()-ADC_therm_Offset;
    if(temp<0)temp=0;
    return temp;
}

void run_temp_check(TEMP_FAULT * ret) {
	//this function looks at all the thermistor temperatures, compares them against limits and returns any faults
    int32_t temp1_fp = get_temp_128(get_temp_counts(THERM_1));
    int32_t temp2_fp = get_temp_128(get_temp_counts(THERM_2));
    int32_t temp1 = temp1_fp / 128;
    int32_t temp2 = temp2_fp / 128;
    tt.n.temp1.value = (temp1_fp*10) / 128;
    tt.n.temp2.value = (temp2_fp*10) / 128;

	// check for faults
	if (temp1 > configuration.temp1_max && configuration.temp1_max) {
        if(ret->fault1_cnt){
            ret->fault1_cnt--;
        }
	}else{
        ret->fault1_cnt = TEMP_FAULT_COUNTER_MAX;
    }
	if (temp2 > configuration.temp2_max && configuration.temp2_max) {
		if(ret->fault2_cnt){
            ret->fault2_cnt--;
        }
	}else{
        ret->fault2_cnt = TEMP_FAULT_COUNTER_MAX;
    }
    
    uint_fast8_t temp1_high = (temp1 > configuration.temp1_setpoint);
    uint_fast8_t temp2_high = (temp2 > configuration.temp2_setpoint);

    switch(configuration.temp2_mode){
        case FAN_NORMAL:
            Fan_Write(temp1_high);
            break;
        case FAN_TEMP1_TEMP2:
            Fan_Write( (temp1_high || temp2_high) ? 1 : 0);
            break;
        case FAN_NOT_USED:
            
            break;
        case FAN_TEMP2_RELAY3:
            Fan_Write(temp1_high);
            temp_pwm_WriteCompare1(temp2_high? 255 :0);
            break;
        case FAN_TEMP2_RELAY4:
            Fan_Write(temp1_high);
            temp_pwm_WriteCompare2(temp2_high? 255 :0);
            break;
    }
    switch(configuration.pid_temp_mode){
        case 0:
            break;
        case 1:
            temp_pwm_WriteCompare1(255-pid_step(&pid_temp,configuration.pid_temp_set*128,temp1_fp));
            break;
        case 2:
            temp_pwm_WriteCompare2(255-pid_step(&pid_temp,configuration.pid_temp_set*128,temp1_fp));
            break;
        case 3:
            temp_pwm_WriteCompare1(255-pid_step(&pid_temp,configuration.pid_temp_set*128,temp2_fp));
            break;
        case 4:
            temp_pwm_WriteCompare2(255-pid_step(&pid_temp,configuration.pid_temp_set*128,temp2_fp));
            break;
    }
	return;
}

uint8_t callback_ntc(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    calc_table_128(count_temp_table, 12 , sizeof(count_temp_table) / sizeof(int16_t),
        configuration.ntc_b, configuration.ntc_r25, configuration.idac);
    return 1;
}

uint8_t CMD_ntc(TERMINAL_HANDLE * handle, uint8_t argCount, char ** args) {
    xSemaphoreTake(adc_sem, portMAX_DELAY);
    
    ttprintf("Connect a precision 10k to therm 1\r\n");
    ttprintf("Press [y] to proceed\r\n");
   
    if(getch(handle, portMAX_DELAY) != 'y'){
        ttprintf("Calibration aborted\r\n");
        xSemaphoreGive(adc_sem);
        return TERM_CMD_EXIT_SUCCESS;
    }
    
    Therm_Mux_Select(THERM_1);
    vTaskDelay(100);
    ADC_therm_StartConvert();
    vTaskDelay(100);
    float temp = ADC_therm_CountsTo_Volts(ADC_therm_GetResult16())*100;
    configuration.idac = temp;
    ttprintf("Calibration finished: %u uA\r\n", configuration.idac);
    ttprintf("Recalculate NTC LUT...\r\n");
    callback_ntc(NULL, 0, handle);
    ttprintf("Finished... Please save to eeprom.\r\n");
    xSemaphoreGive(adc_sem);
    return TERM_CMD_EXIT_SUCCESS;
}

void calib_adc(){
    
    IDAC_therm_SetValue(THERM_DAC_VAL*3);
    Therm_Mux_Select(THERM_GND);
    vTaskDelay(50);
    int32_t cnt=0;
    for(uint8_t i = 0;i<4;i++){
        ADC_therm_StartConvert();
        vTaskDelay(50);
        cnt += ADC_therm_GetResult16();
        if(i==3){
            cnt /= 4;
            ADC_therm_SetOffset(cnt);
            alarm_push(ALM_PRIO_INFO, "ADC: Temperature ADC offset", cnt);
        }
    }    
}

uint8_t callback_temp_pid(parameter_entry * params, uint8_t index, TERMINAL_HANDLE * handle){
    pid_new(&pid_temp,configuration.pid_temp_p,configuration.pid_temp_i,0,10,8,false);
    pid_set_anti_windup(&pid_temp,0,255);
    pid_set_limits(&pid_temp,0,255);
    if(pid_temp._cfg_err==true){
        ttprintf("PID: Thermistor config error");
        alarm_push(ALM_PRIO_WARN, "PID: Thermistor config error", ALM_NO_VALUE);  
    }
    return pdFAIL;
}


/* `#END` */
/* ------------------------------------------------------------------------ */
/*
 * This is the main procedure that comprises the task.  Place the code required
 * to preform the desired function within the merge regions of the task procedure
 * to add functionality to the task.
 */
void tsk_thermistor_TaskProc(void *pvParameters) {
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
    
    adc_sem = xSemaphoreCreateBinary();
    xSemaphoreGive(adc_sem);
    
	initialize_thermistor();
    calib_adc();

    IDAC_therm_SetValue(THERM_DAC_VAL);
    
    callback_ntc(NULL,0,NULL);
    
    TEMP_FAULT temp;
    temp.fault1_cnt = TEMP_FAULT_COUNTER_MAX;
    temp.fault2_cnt = TEMP_FAULT_COUNTER_MAX;
    
    callback_temp_pid(NULL,0,NULL);

	/* `#END` */
    alarm_push(ALM_PRIO_INFO, "TASK: Thermistor started", ALM_NO_VALUE);
	for (;;) {
        xSemaphoreTake(adc_sem, portMAX_DELAY);
		/* `#START TASK_LOOP_CODE` */
        run_temp_check(&temp);
        
                
        if(temp.fault1_cnt == 0){
            if(sysfault.temp1==0){
                alarm_push_scaled(ALM_PRIO_CRITICAL, "NTC: Temperature Therm1 high", tt.n.temp1.value, tt.n.temp1.divider, tt.n.temp1.unit);
            }
            sysfault.temp1 = 1;
        }
        
        if(temp.fault2_cnt == 0){
            if(sysfault.temp2==0){
                alarm_push_scaled(ALM_PRIO_CRITICAL, "NTC: Temperature Therm2 high", tt.n.temp2.value, tt.n.temp2.divider, tt.n.temp2.unit);
            }
            sysfault.temp2 = 1;
        }
        xSemaphoreGive(adc_sem);
      
		/* `#END` */
        if(configuration.pid_temp_mode != 0){
            vTaskDelay(100 / portTICK_PERIOD_MS);
        } else {
		    vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
	}
}
/* ------------------------------------------------------------------------ */
void tsk_thermistor_Start(void) {
	/*
	 * Insert task global memeory initialization here. Since the OS does not
	 * initialize ANY global memory, execute the initialization here to make
	 * sure that your task data is properly 
	 */
	/* `#START TASK_GLOBAL_INIT` */

	/* `#END` */

	if (tsk_thermistor_initVar != 1) {

		/*
	 	* Create the task and then leave. When FreeRTOS starts up the scheduler
	 	* will call the task procedure and start execution of the task.
	 	*/
		xTaskCreate(tsk_thermistor_TaskProc, "Therm", STACK_THERMISTOR, NULL, PRIO_THERMISTOR, &tsk_thermistor_TaskHandle);
		tsk_thermistor_initVar = 1;
	}
}
/* ------------------------------------------------------------------------ */
/* ======================================================================== */
/* [] END OF FILE */
