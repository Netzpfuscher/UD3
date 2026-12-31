#include "sim_hw.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <math.h>
#include "telemetry.h"
#include "cli_common.h"
#include "sim_config.h"
#include "ZCDtoPWM.h"
#include "FreeRTOS.h"
#include "task.h"

uint8_t ZCDref_Data=0;
uint8_t FB_THRSH_DAC_Data=0;

uint8_t system_fault_Control=0;
uint8_t system_fault_Read(){
	return system_fault_Control;
}


uint8_t interrupter1_control_Control=0;
uint16_t sim_int1_period = 65000;
uint16_t sim_int1_compare = 64999;
uint16_t sim_int1_compare2 = 0;
uint8_t QCW_enable_Control=0;
uint8_t IVO_UART_Control=0;
uint8_t IVO_Control=0;

/*
 * Simulated CT1 peak detector.
 *
 * The real ADC_peak block is a 12-bit converter fed by the CT1 burden.
 * We model it as 1 mV per count (4096 mV full scale, matching the 4.096 V
 * DAC reference), so the firmware's normal ct1_ratio/ct1_burden calibration
 * converts these counts back into primary amperes.
 */
#define SIM_ADC_PEAK_MAX_COUNTS 4095u
static uint16_t sim_primary_current_counts = 0;

void sim_hw_set_primary_current_counts(uint16_t counts){
	sim_primary_current_counts = (counts > SIM_ADC_PEAK_MAX_COUNTS) ? SIM_ADC_PEAK_MAX_COUNTS : counts;
}

int16_t ADC_peak_GetResult16(){
	return (int16_t)sim_primary_current_counts;
}

int32_t ADC_peak_CountsTo_mVolts(int32_t counts){
	return counts;
}

float ADC_peak_CountsTo_Volts(int32_t counts){
	return (float)counts / 1000.0f;
}

/*
 * Simulated resonant response for explicit one-shot pulses (autotune and
 * the "oneshot" command). The sweep changes configuration.start_freq in
 * 0.1 kHz units, so a Lorentzian around a configurable resonance gives the
 * autotune algorithm a realistic peak to find. Override the defaults with
 * UD3SIM_RESONANCE and UD3SIM_RESONANCE_BW (both in 0.1 kHz units).
 * Height at the resonance: bus voltage * pulse width / 70 uH (about 250 A with the simulated 348 V bus and 50 us).
 * Every reading is cut at the pulse's current limit (the CT1 DAC value), like the comparator cuts the pulse. A lower
 * reading of the bus voltage ("set r_bus", e.g. 100 for about 70 V) or a shorter tune_pw keeps a sweep below its limit.
 *
 * More shapes for testing the tune sweep (none of them set: the curve above):
 *   UD3SIM_RESONANCE2       a second resonance (0.1 kHz), like the split poles of a DRSSTC; 0 or unset: none
 *   UD3SIM_RESONANCE2_BW    its width (0.1 kHz), default UD3SIM_RESONANCE_BW
 *   UD3SIM_RESONANCE2_GAIN  its height relative to the first one, default 1.0 (the sum is limited like one peak)
 *   UD3SIM_RESONANCE_OFF=1  no resonance at all: every pulse reads UD3SIM_FLAT amps (default 0, also with the bus
 *                           off, like an offset of the CT)
 *   UD3SIM_NOISE            noise in amps (standard deviation, Gaussian) added to every pulse's reading (never below 0)
 *   UD3SIM_SEED             seed of the noise (default 1: the same noise in every run)
 *   UD3SIM_SPIKE_AT         the pulse with this number (1: the first one-shot pulse after the start) reads its current
 *                           limit, like a noise spike; 0 or unset: none
 *   UD3SIM_SPIKE_LEN        number of pulses in a row from UD3SIM_SPIKE_AT that read the limit, default 1
 */
#define SIM_PRIMARY_L_HENRY 70e-6f
static uint8_t sim_resonance_configured = 0;
static uint16_t sim_resonance_freq = 0;
static uint16_t sim_resonance_bw = 0;
static uint16_t sim_resonance2_freq = 0;
static uint16_t sim_resonance2_bw = 0;
static float sim_resonance2_gain = 1.0f;
static uint8_t sim_resonance_off = 0;
static float sim_flat_amps = 0.0f;
static float sim_noise_amps = 0.0f;
static uint32_t sim_spike_at = 0;
static uint32_t sim_spike_len = 1;
static uint32_t sim_oneshot_count = 0;
static TickType_t sim_primary_hold_until = 0;

static float sim_env_float(const char * name, float def){
	const char * v = getenv(name);
	return (v && *v) ? (float)atof(v) : def;
}

static void sim_resonance_config(void){
	if(sim_resonance_configured) return;
	sim_resonance_configured = 1;
	const char *freq = getenv("UD3SIM_RESONANCE");
	const char *bw = getenv("UD3SIM_RESONANCE_BW");
	sim_resonance_freq = freq ? (uint16_t)atoi(freq) : 630;
	sim_resonance_bw = bw ? (uint16_t)atoi(bw) : 25;
	if(sim_resonance_bw == 0) sim_resonance_bw = 25;
	const char *freq2 = getenv("UD3SIM_RESONANCE2");
	sim_resonance2_freq = freq2 ? (uint16_t)atoi(freq2) : 0;
	sim_resonance2_bw = (uint16_t)sim_env_float("UD3SIM_RESONANCE2_BW", sim_resonance_bw);
	if(sim_resonance2_bw == 0) sim_resonance2_bw = sim_resonance_bw;
	sim_resonance2_gain = sim_env_float("UD3SIM_RESONANCE2_GAIN", 1.0f);
	sim_resonance_off = sim_env_float("UD3SIM_RESONANCE_OFF", 0.0f) != 0.0f;
	sim_flat_amps = sim_env_float("UD3SIM_FLAT", 0.0f);
	sim_noise_amps = sim_env_float("UD3SIM_NOISE", 0.0f);
	sim_spike_at = (uint32_t)sim_env_float("UD3SIM_SPIKE_AT", 0.0f);
	sim_spike_len = (uint32_t)sim_env_float("UD3SIM_SPIKE_LEN", 1.0f);
	srand((unsigned)sim_env_float("UD3SIM_SEED", 1.0f));
}

/** Gaussian noise with standard deviation 1 (Box-Muller) */
static float sim_gauss(void){
	float u1 = ((float)rand() + 1.0f) / ((float)RAND_MAX + 2.0f);
	float u2 = ((float)rand() + 1.0f) / ((float)RAND_MAX + 2.0f);
	return sqrtf(-2.0f * logf(u1)) * cosf(6.2831853f * u2);
}

/*
 * UD3SIM_PULSE_LOG=<file>: for tests. "P" lines: every one-shot pulse (pulse width, the DAC value the pulse model
 * uses, period, compare 1 and 2, both DAC values of the soft start). "X" lines: the same registers while the
 * external interrupter is on, whenever they change (checked by the simulation task).
 */
static FILE *sim_pulse_log = NULL;
static int8_t sim_pulse_log_open = 0;   //0: not tried yet, 1: open, -1: not set
static FILE *sim_hw_pulse_log(void){
	if(sim_pulse_log_open == 0){
		const char *path = getenv("UD3SIM_PULSE_LOG");
		sim_pulse_log = (path && *path) ? fopen(path, "w") : NULL;
		sim_pulse_log_open = sim_pulse_log ? 1 : -1;
	}
	return sim_pulse_log;
}
static void sim_hw_log_regs(FILE *f, char tag, uint32_t pw_us, uint32_t dac){
	fprintf(f, "%c pw=%u dac=%u prd=%u cmp1=%u cmp2=%u dac0=%u dac1=%u\n", tag, (unsigned)pw_us, (unsigned)dac,
	        sim_int1_period, sim_int1_compare, sim_int1_compare2, ct1_dac_val[0], ct1_dac_val[1]);
	fflush(f);
}
void sim_hw_log_ext(void){
	static uint32_t last = 0xFFFFFFFFu, last2 = 0xFFFFFFFFu;
	FILE *f = sim_hw_pulse_log();
	if(!f || !configuration.ext_interrupter) return;
	uint32_t now = ((uint32_t)sim_int1_period << 16) | sim_int1_compare;
	uint32_t now2 = ((uint32_t)sim_int1_compare2 << 16) | ((uint32_t)ct1_dac_val[0] << 8) | ct1_dac_val[1];
	if(now == last && now2 == last2) return;
	last = now;
	last2 = now2;
	sim_hw_log_regs(f, 'X', configuration.max_tr_pw, ct1_dac_val[1]);
}

void sim_hw_oneshot(uint32_t pw_us, uint8_t dac_current){
	FILE *log = sim_hw_pulse_log();
	if(log) sim_hw_log_regs(log, 'P', pw_us, dac_current);
	sim_resonance_config();
	if(pw_us == 0 || configuration.ct1_ratio == 0 || configuration.ct1_burden == 0){
		return;
	}

	//the CT1 comparator ends the pulse when the current reaches the DAC limit: the reading is cut at the limit at every
	//frequency where the coil would draw more (a flat top), not scaled down
	float limit = (float)dac_current * DAC_VOLTS_PER_STEP * 10.0f *
	              (float)configuration.ct1_ratio / (float)configuration.ct1_burden;
	float peak = (float)tt.n.bus_v.value * (float)pw_us * 1e-6f / SIM_PRIMARY_L_HENRY;

	float detune = ((float)configuration.start_freq - (float)sim_resonance_freq) /
	               (float)sim_resonance_bw;
	float amps = peak / (1.0f + detune * detune);
	if(sim_resonance2_freq){
		float detune2 = ((float)configuration.start_freq - (float)sim_resonance2_freq) /
		                (float)sim_resonance2_bw;
		amps += sim_resonance2_gain * peak / (1.0f + detune2 * detune2);
	}
	if(amps > limit) amps = limit;
	if(sim_resonance_off) amps = sim_flat_amps;
	if(sim_noise_amps > 0.0f){
		amps += sim_noise_amps * sim_gauss();
		if(amps < 0.0f) amps = 0.0f;
	}
	sim_oneshot_count++;
	if(sim_spike_at && sim_oneshot_count >= sim_spike_at && sim_oneshot_count - sim_spike_at < sim_spike_len){
		amps = limit;
	}

	float counts = amps * (float)configuration.ct1_burden * 100.0f /
	               (float)configuration.ct1_ratio;
	if(counts > 4095.0f) counts = 4095.0f;
	sim_hw_set_primary_current_counts((uint16_t)(counts + 0.5f));

	//Keep the periodic voice model from overwriting this pulse before it is read.
	//Cover the largest autotune delay (200 ms) so the sweep can read the result.
	sim_primary_hold_until = xTaskGetTickCount() + pdMS_TO_TICKS(250);
}

uint8_t sim_hw_primary_hold_active(void){
	return ((int32_t)(xTaskGetTickCount() - sim_primary_hold_until) < 0) ? 1 : 0;
}

int32_t ADC_CountsTo_mVolts(int32_t counts){
	return 0;
}

float ADC_therm_CountsTo_Volts(int32_t counts){
	return 0.0;
}


void CT_MUX_Start();
void ADC_peak_Start();
void Sample_Hold_1_Start();
void Comp_1_Start();
void ADC_Start();


uint8_t sim_hw_CT_Mux = 0;
void CT_MUX_Select(uint8_t val){
	sim_hw_CT_Mux=val;
}


uint8_t sim_hw_Relay1 = 0;
uint8_t sim_hw_Relay2 = 0;
void Relay1_Write(uint8_t val){
	sim_hw_Relay1 = val;
}
void Relay2_Write(uint8_t val){
	sim_hw_Relay2 = val;
}
uint8_t Relay1_Read(){
	return sim_hw_Relay1;
}
uint8_t Relay2_Read(){
	return sim_hw_Relay2;
}


uint32_t SG_cnt=0;
uint32_t SG_Timer_ReadCounter(){
	struct timeval tv;
    gettimeofday(&tv,NULL);
	float temp = tv.tv_usec / 3.3333;
	return (temp);
}

uint32_t OnTime_cnt=0;
uint32_t OnTimeCounter_ReadCounter(){
	return OnTime_cnt;
}
void OnTimeCounter_WriteCounter(uint32_t val){
	OnTime_cnt = val;
}

uint8_t  no_fb_reg_Read(){
	return 0;
}

uint8_t led[4];
void LED_com_Write(uint8_t val){
	led[0]=val;
}
void LED_sysfault_Write(uint8_t val){
	led[1]=val;
}
void LED3_Write(uint8_t val){
	led[2]=val;
}
void LED4_Write(uint8_t val){
	led[3]=val;
}

uint8_t DDS32_en[4] = {};
uint32_t DDS32_freq[4] = {};
void DDS32_1_Enable_ch(uint8_t ch){
	DDS32_en[ch]=1;
}
void DDS32_1_Disable_ch(uint8_t ch){
	DDS32_en[ch]=0;
}
void DDS32_2_Enable_ch(uint8_t ch){
	DDS32_en[2+ch]=1;
}
void DDS32_2_Disable_ch(uint8_t ch){
	DDS32_en[2+ch]=0;
}

uint32_t DDS32_1_SetFrequency_FP8(uint8_t ch,uint32_t freq){
	DDS32_freq[ch]=freq;
	return freq>>8;
}
uint32_t DDS32_2_SetFrequency_FP8(uint8_t ch,uint32_t freq){
	DDS32_freq[2+ch]=freq;
	return freq>>8;
}

uint32_t DDS32_noise[4] = {};
void DDS32_1_WriteRand0(uint32_t rnd){
    DDS32_noise[0] = rnd;
}
void DDS32_1_WriteRand1(uint32_t rnd){
    DDS32_noise[1] = rnd;
}
void DDS32_2_WriteRand0(uint32_t rnd){
    DDS32_noise[2] = rnd;
}
void DDS32_2_WriteRand1(uint32_t rnd){
    DDS32_noise[3] = rnd;
}




const uint32_t uid[2]={123456,456789};
void CyGetUniqueId(uint32_t * val){
	val[0] = uid[0];
	val[1] = uid[1];
}

uint16_t ADC_therm_Offset=0;
uint16_t ADC[2]={1800,1800};
static uint16_t* adc_data = &ADC[0];
void Therm_Mux_Select(uint8_t ch){
	if(ch >= 2) ch = 0;
	
	if(tt.n.avg_power.value<1000){
		if(ADC[ch]<1800){
			ADC[ch]+=10;
		}
	}else{
		if(ADC[ch]>500){
			ADC[ch]-=tt.n.avg_power.value/1000;
		}
	}
	
	adc_data = &ADC[ch];
}
uint16_t ADC_therm_GetResult16(){
	return *adc_data;
}

uint8_t relay[4]={0,0,0,0};
void Relay3_Write(uint8_t val){
	relay[2] = val;
}
void Relay4_Write(uint8_t val){
relay[3] = val;
}
uint8_t Relay3_Read(){
	return relay[2];
}
uint8_t Relay4_Read(){
	return relay[3];
}

/* Board revision straps VB0-VB5 (grounded = 1 bit). None by default, so hw_rev is an ordinary parameter here;
 * UD3SIM_HW_REV_BITS=<0..63> fakes a strapped board (1 = 3.1b, 2 = 3.1c: hw_rev fixed to it; 3..63 unknown). */
static int sim_hw_rev_bits = -1;   //-1: not read yet, -2: not set
static void sim_hw_rev_init(void){
	if(sim_hw_rev_bits != -1) return;
	const char * v = getenv("UD3SIM_HW_REV_BITS");
	sim_hw_rev_bits = (v && *v) ? (atoi(v) & 0x3F) : -2;
}
uint8_t sim_hw_rev_bits_set(void){
	sim_hw_rev_init();
	return sim_hw_rev_bits >= 0;
}
static uint8_t sim_vb(uint8_t bit){
	sim_hw_rev_init();
	if(sim_hw_rev_bits < 0) return 1;
	return ((sim_hw_rev_bits >> bit) & 1) ? 0 : 1;   //the pin reads low when grounded
}
uint8_t VB0_Read(){
	return sim_vb(0);
}
uint8_t VB1_Read(){
	return sim_vb(1);
}
uint8_t VB2_Read(){
	return sim_vb(2);
}
uint8_t VB3_Read(){
	return sim_vb(3);
}
uint8_t VB4_Read(){
	return sim_vb(4);
}
uint8_t VB5_Read(){
	return sim_vb(5);
}
uint8_t Fan=0;
void Fan_Write(uint8_t val){
	Fan = val;
}
uint8_t Fan_Read(){
	return Fan;
}

#define CYDEV_EEPROM_ROW_SIZE 0x00000010u
#define EEPROM_SIZE 2048
uint8_t eeprom[EEPROM_SIZE];

void EEPROM_1_Start(){
	// With a settings file (--config) the EEPROM starts empty; sim_config_load fills it
	if(sim_options.config_path) return;
	FILE *fp;
	fp = fopen("eeprom.txt", "r");
	if(fp == NULL) return;
	
	for(uint32_t i = 0; i<sizeof(eeprom); i++){
		int c = fgetc(fp);
		if(c==EOF) break;
		eeprom[i] = c;
		
	}
	fclose(fp);
	
};


uint8_t EEPROM_1_Write(const uint8 * rowData, uint8 rowNumber){
	uint16_t start = rowNumber * CYDEV_EEPROM_ROW_SIZE;
	if(((uint32_t)start + CYDEV_EEPROM_ROW_SIZE) > EEPROM_SIZE) return 1;
	memcpy(eeprom+start,rowData,CYDEV_EEPROM_ROW_SIZE);
	if(sim_options.config_path){
		sim_config_eeprom_written();
		return 0;
	}
	FILE *fp = fopen("eeprom.txt", "w");
	if(fp == NULL) return 1;

	for(uint32_t i = 0;i<EEPROM_SIZE;i++){
		fputc(eeprom[i],fp);
	}
	fclose(fp);
	return 0;
}
uint8_t EEPROM_1_ReadByte(uint16 address){
	if(address >= EEPROM_SIZE) return 0xFF;
	return eeprom[address];
}

void vTaskEnterCritical() {}
void vTaskExitCritical() {}

static uint8_t interrupterTimebaseCtrl = 0;

void interrupterTimebase_WriteControlRegister(uint8_t value) {
    interrupterTimebaseCtrl = value;
}
uint8_t interrupterTimebase_ReadControlRegister() {
    return interrupterTimebaseCtrl;
}
uint8_t interrupterTimebase_ReadStatusRegister() {
    // TODO implement?
    return 0;
}

cystatus CyDmaChStatus(uint8 chHandle, uint8 * currentTd, uint8 * state) {
    if (currentTd) { *currentTd = 0; }
    if (state) { *state = 0; }
    return CYRET_SUCCESS;
}
