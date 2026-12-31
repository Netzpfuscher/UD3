/*
 * Stand-ins for firmware parts the synth never uses (UART, telemetry output, analog measurements, charging, thermistors,
 * hardware gauges, terminal apps). The compiled firmware files reference them, so they have to exist; none of them is
 * on the MIDI -> VMS -> signal generator path. The real headers are included so every signature is checked.
 */
#include <stdint.h>
#include <string.h>

#include "sim_hw.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "stream_buffer.h"
#include "cli_common.h"
#include "telemetry.h"
#include "TTerm.h"
#include "apps.h"
#include "UART.h"
#include "system.h"
#include "helper/debug.h"
#include "helper/digipot.h"
#include "tasks/tsk_cli.h"
#include "tasks/tsk_sid.h"
#include "tasks/tsk_analog.h"
#include "tasks/tsk_overlay.h"
#include "tasks/tsk_thermistor.h"
#include "tasks/tsk_hwGauge.h"

/* Telemetry values the firmware writes (tsk_overlay.c); nobody reads them in the preview */
TELEMETRY tt;
HWGauge hwGauges;

/* Terminal / MIN transport state (tsk_cli.c, debug.c) */
TERMINAL_HANDLE *debug_port = NULL;
uint8_t debug_id = 0xff;
port_str min_port[NUM_MIN_CON];
TERMINAL_HANDLE *min_handle[NUM_MIN_CON];
/* SID input queue (tsk_sid.c); NULL = SID input not running */
xQueueHandle qSID = NULL;
/* Bus charging state machine command (tsk_analog.c) */
volatile uint8 bus_command;

size_t ptr_is_freeable(void *ptr) {
    (void) ptr;
    /* Never free: a few bytes of leaked alarm/terminal text are fine in the preview */
    return 0;
}

uint8_t REGISTER_apps(TermCommandDescriptor *desc) {
    (void) desc;
    return 0;
}

/* Telemetry output to Teslaterm (tsk_overlay.c) */
void init_tt(uint8_t with_chart, TERMINAL_HANDLE *handle) {
    (void) with_chart; (void) handle;
}

void stop_overlay_task(TERMINAL_HANDLE *handle) {
    (void) handle;
}

void tsk_overlay_chart_start() {
}

void init_telemetry() {
}

void recalc_telemetry_limits() {
}

/* Thermistors (tsk_thermistor.c) */
uint8_t callback_temp_pid(parameter_entry *params, uint8_t index, TERMINAL_HANDLE *handle) {
    (void) params; (void) index; (void) handle;
    return 1;
}

uint8_t callback_ntc(parameter_entry *params, uint8_t index, TERMINAL_HANDLE *handle) {
    (void) params; (void) index; (void) handle;
    return 1;
}

/* Hardware gauges (tsk_hwGauge.c) */
uint8_t callback_hwGauge(parameter_entry *params, uint8_t index, TERMINAL_HANDLE *handle) {
    (void) params; (void) index; (void) handle;
    return 1;
}

/* Analog measurements and bus charging (tsk_analog.c) */
void tsk_analog_recalc_drive_top(float factor) {
    (void) factor;
}

uint16_t read_driver_mv() {
    return 15000;
}

void initialize_charging(void) {
}

void reconfig_charge_timer() {
}

adc_sample_t *tsk_analog_get_readable_buffer() {
    static adc_sample_t empty[64];
    return empty;
}

void digipot_set_voltage(float voltage) {
    (void) voltage;
}

/* Hardware revision (system.c) */
uint8_t SYS_detect_hw_rev(void) {
    return 0;
}

char *SYS_get_rev_string(uint8_t rev) {
    (void) rev;
    return "PC preview";
}

/* UART (simulator/UART.c) */
void UART_Start(void) {
}

uint32_t UART_GetRxBufferSize() {
    return 0;
}

uint32_t UART_GetTxBufferSize() {
    return 0;
}

void UART_PutChar(uint8_t byte) {
    (void) byte;
}

uint8_t UART_GetByte() {
    return 0;
}

void UART_start_frame() {
}

void UART_end_frame() {
}

/* Parts of the FreeRTOS API only reachable from the terminal/MIN transport */
BaseType_t xQueuePeekIndex(QueueHandle_t queue, void *const buffer, uint32_t index, TickType_t wait) {
    (void) queue; (void) buffer; (void) index; (void) wait;
    return pdFALSE;
}

BaseType_t xStreamBufferIsEmpty(StreamBufferHandle_t buffer) {
    (void) buffer;
    return pdTRUE;
}

void vStreamBufferDelete(StreamBufferHandle_t buffer) {
    (void) buffer;
}

/* tasks/tsk_analog.c isn't compiled in: no bus current is measured in the preview. Only the grid status text of
 * cli_common.c and tsk_duty.c's limiter update read it; the preview never runs that update (no duty task), so the
 * breaker limiter stays at full current whatever grid_fuse is set to. */
int32_t tsk_analog_bus_i_avg_dA(void) {
    return 0;
}

/* The simulator's command line options (simulator/sim_config.c isn't compiled in), read by sim_hw.c's EEPROM
 * functions: all zero = no --config file, the EEPROM behaves as without options. Only UD3 trees that have
 * sim_config.h use them. */
#if __has_include("sim_config.h")
#include "sim_config.h"
sim_options_t sim_options;
#endif
