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
 * @file tsk_min.c
 * @brief MIN protocol task implementation
 *
 * See tsk_min.h for function documentation.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>

#include "tsk_min.h"
#include "tsk_sid.h"
#include "tsk_midi.h"
#include "tsk_cli.h"
#include "tsk_fault.h"
#include "tsk_overlay.h"
#include "tsk_eth_common.h"
#include "alarmevent.h"
#include "clock.h"
#include "version.h"
#include "SignalGenerator.h"
#include "SidProcessor.h"

#include "helper/printf.h"
#include "helper/debug.h"

#include "TTerm.h"
#include "cli_basic.h"

#include "helper/nvm.h"
#include "helper/buffer.h"
#include "NoteMapper.h"
#include "VMS.h"
#include "VMSWrapper.h"

xTaskHandle tsk_min_TaskHandle;
uint8 tsk_min_initVar = 0u;

SemaphoreHandle_t min_Semaphore;


/* ------------------------------------------------------------------------ */
/*
 * Place user included headers, defines and task global data in the
 * below merge region section.
 */
/* `#START USER_INCLUDE SECTION` */
#include "cli_common.h"
#include "tsk_priority.h"

#include "min_id.h"
#include "telemetry.h"
#include "tasks/tsk_analog.h"
#include "helper/teslaterm.h"
#include "stream_buffer.h" 
#include "helper/printf.h" 

struct min_context min_ctx;
struct _time min_time;

/* ── MIN three-way session handshake ───────────────────────────────────── */
typedef enum {
	MIN_HS_LISTEN = 0,
	MIN_HS_SYN_RECEIVED,
	MIN_HS_ESTABLISHED,
} min_handshake_state_t;

static min_handshake_state_t min_hs_state = MIN_HS_LISTEN;
static uint32_t min_hs_peer_nonce;
static uint32_t min_hs_local_nonce;
static uint32_t min_hs_deadline_ms;
static uint32_t min_hs_last_required_ms;
static uint16_t min_hs_nonce_counter;
static uint32_t min_hs_syn_count;
static uint32_t min_hs_established_count;
static uint32_t min_hs_rejected_count;
static uint32_t min_hs_timeout_count;
static uint32_t min_hs_required_count;
static uint8_t min_hs_required_pending;
#define MIN_HS_TIMEOUT_MS 2000U
#define MIN_HS_REQUIRED_INTERVAL_MS 500U
#define MIN_HS_SYN_LEN 5U
#define MIN_HS_RESPONSE_LEN 9U
#define MIN_HS_REQUIRED_WIRE_SIZE 16U

static uint32_t min_hs_read_be32(const uint8_t *data, uint8_t offset) {
	return ((uint32_t)data[offset] << 24) |
		   ((uint32_t)data[offset + 1] << 16) |
		   ((uint32_t)data[offset + 2] << 8) |
		   (uint32_t)data[offset + 3];
}

static void min_hs_write_be32(uint8_t *data, uint8_t offset, uint32_t value) {
	data[offset] = (uint8_t)(value >> 24);
	data[offset + 1] = (uint8_t)(value >> 16);
	data[offset + 2] = (uint8_t)(value >> 8);
	data[offset + 3] = (uint8_t)value;
}

static uint32_t min_hs_generate_nonce(void) {
	min_hs_nonce_counter++;
	uint32_t value = (min_time_ms() * 2654435761U) ^
					 ((uint32_t)(uintptr_t)&min_hs_nonce_counter) ^
					 ((uint32_t)min_hs_nonce_counter * 2246822519U) ^
					 0xA5A5A5A5U;
	return value ? value : 1U;
}

static bool min_hs_is_control(uint8_t command) {
	return command == CMD_HELLO_SYN || command == CMD_HELLO_SYN_ACK ||
		   command == CMD_HELLO_ACK || command == CMD_HELLO_REQUIRED;
}

static bool min_hs_is_established(void) {
	return min_hs_state == MIN_HS_ESTABLISHED;
}

static void min_hs_send_syn_ack(void) {
	uint8_t payload[10];
	payload[0] = CMD_HELLO_SYN_ACK;
	payload[1] = MIN_HANDSHAKE_VERSION;
	min_hs_write_be32(payload, 2, min_hs_peer_nonce);
	min_hs_write_be32(payload, 6, min_hs_local_nonce);
	min_queue_frame(&min_ctx, MIN_ID_COMMAND, payload, sizeof(payload));
}

static void min_hs_send_required(void) {
	if (min_hs_is_established()) {
		min_hs_required_pending = 0;
		return;
	}
	if (min_tx_space(0) < MIN_HS_REQUIRED_WIRE_SIZE) {
		min_hs_required_pending = 1;
		return;
	}
	uint32_t now = min_time_ms();
	if (min_hs_last_required_ms != 0 &&
	    (uint32_t)(now - min_hs_last_required_ms) < MIN_HS_REQUIRED_INTERVAL_MS) {
		min_hs_required_pending = 1;
		return;
	}
	min_hs_required_pending = 0;
	min_hs_last_required_ms = now;
	min_hs_required_count++;
	uint8_t payload[2] = {CMD_HELLO_REQUIRED, MIN_HANDSHAKE_VERSION};
	/* Do not consume a transport sequence here: a client that missed the
	 * session must be able to reset its local transport and send SYN at seq 0. */
	min_send_frame(&min_ctx, MIN_ID_COMMAND, payload, sizeof(payload));
}

static void min_hs_reset(void) {
	min_hs_state = MIN_HS_LISTEN;
	min_hs_peer_nonce = 0;
	min_hs_local_nonce = 0;
	min_hs_deadline_ms = 0;
}

static void min_hs_init(void) {
	min_hs_reset();
	min_hs_last_required_ms = 0;
	min_hs_nonce_counter = 0;
	min_hs_syn_count = 0;
	min_hs_established_count = 0;
	min_hs_rejected_count = 0;
	min_hs_timeout_count = 0;
	min_hs_required_count = 0;
	min_hs_required_pending = 0;
}

static void min_hs_poll(void) {
	if (min_hs_required_pending) {
		min_hs_send_required();
	}
	if (min_hs_state == MIN_HS_SYN_RECEIVED && min_hs_deadline_ms != 0) {
		if ((int32_t)(min_time_ms() - min_hs_deadline_ms) >= 0) {
			min_hs_timeout_count++;
			min_hs_reset();
		}
	}
}

/* Returns true if the command was consumed by the handshake. */
static bool min_hs_handle_command(uint8_t command, uint8_t *payload, uint8_t len) {
	switch (command) {
		case CMD_HELLO_SYN: {
			if (len < MIN_HS_SYN_LEN || payload[0] != MIN_HANDSHAKE_VERSION) {
				min_hs_rejected_count++;
				min_hs_send_required();
				return true;
			}
			min_hs_syn_count++;
			uint32_t peer_nonce = min_hs_read_be32(payload, 1);
			if ((min_hs_state == MIN_HS_ESTABLISHED || min_hs_state == MIN_HS_SYN_RECEIVED) &&
				peer_nonce == min_hs_peer_nonce) {
				min_hs_send_syn_ack();
				return true;
			}
			min_hs_peer_nonce = peer_nonce;
			min_hs_local_nonce = min_hs_generate_nonce();
			min_hs_state = MIN_HS_SYN_RECEIVED;
			min_hs_deadline_ms = min_time_ms() + MIN_HS_TIMEOUT_MS;
			if (min_hs_deadline_ms == 0) min_hs_deadline_ms = 1;
			min_hs_send_syn_ack();
			return true;
		}
		case CMD_HELLO_ACK:
			/* Retransmitted ACKs are normal after the device's transport ACK
			 * was lost; never tear down an established session for a duplicate. */
			if (min_hs_state == MIN_HS_ESTABLISHED) {
				return true;
			}
			if (len < MIN_HS_RESPONSE_LEN || payload[0] != MIN_HANDSHAKE_VERSION) {
				min_hs_rejected_count++;
				min_hs_reset();
				min_hs_send_required();
				return true;
			}
			if (min_hs_state == MIN_HS_SYN_RECEIVED &&
				min_hs_read_be32(payload, 1) == min_hs_peer_nonce &&
				min_hs_read_be32(payload, 5) == min_hs_local_nonce) {
				min_hs_state = MIN_HS_ESTABLISHED;
				min_hs_deadline_ms = 0;
				min_hs_required_pending = 0;
				min_hs_established_count++;
			} else {
				min_hs_rejected_count++;
				min_hs_reset();
				min_hs_send_required();
			}
			return true;
		case CMD_HELLO_SYN_ACK:
		case CMD_HELLO_REQUIRED:
			return true;
		default:
			return false;
	}
}

void min_handshake_get_status(min_handshake_status_t *status) {
	status->state = (uint8_t)min_hs_state;
	status->peer_nonce = min_hs_peer_nonce;
	status->local_nonce = min_hs_local_nonce;
	status->syn_count = min_hs_syn_count;
	status->established_count = min_hs_established_count;
	status->rejected_count = min_hs_rejected_count;
	status->timeout_count = min_hs_timeout_count;
	status->required_count = min_hs_required_count;
}

void min_handshake_reset_stats(void) {
	min_hs_syn_count = 0;
	min_hs_established_count = 0;
	min_hs_rejected_count = 0;
	min_hs_timeout_count = 0;
	min_hs_required_count = 0;
}

uint32_t uart_bytes_rx=0;
uint32_t uart_bytes_tx=0;


/* ── Hardware signal metadata and streaming ────────────────────────────── */
#define SIGNAL_KIND_INPUT 0
#define SIGNAL_KIND_OUTPUT 1
#define SIGNAL_KIND_ANALOG 2

#define SIGNAL_CMD_METADATA 1
#define SIGNAL_CMD_STREAM 2
#define SIGNAL_RSP_METADATA 0x80
#define SIGNAL_RSP_METADATA_END 0x81
#define SIGNAL_RSP_VALUES 0x82

#define SIGNAL_STREAM_INTERVAL_MS 100U

typedef struct {
	uint8_t id;
	uint8_t kind;
	const char *name;
	const char *unit;
	int32_t min_value;
	int32_t max_value;
	int32_t divider;
} hw_signal_meta_t;

static const hw_signal_meta_t hw_signals[] = {
	{0,  SIGNAL_KIND_INPUT,  "UVLO",             "",   0, 1, 1},
	{1,  SIGNAL_KIND_INPUT,  "Clock failure",    "",   0, 1, 1},
	{2,  SIGNAL_KIND_INPUT,  "Combined fault",   "",   0, 1, 1},
	{3,  SIGNAL_KIND_INPUT,  "Fault UVLO",       "",   0, 1, 1},
	{4,  SIGNAL_KIND_INPUT,  "Fault temp1",      "",   0, 1, 1},
	{5,  SIGNAL_KIND_INPUT,  "Fault temp2",      "",   0, 1, 1},
	{6,  SIGNAL_KIND_INPUT,  "Fuse",             "",   0, 1, 1},
	{7,  SIGNAL_KIND_INPUT,  "Charging",         "",   0, 1, 1},
	{8,  SIGNAL_KIND_INPUT,  "Watchdog",         "",   0, 1, 1},
	{9,  SIGNAL_KIND_INPUT,  "EEPROM",           "",   0, 1, 1},
	{10, SIGNAL_KIND_INPUT,  "Bus undervoltage", "",   0, 1, 1},
	{11, SIGNAL_KIND_INPUT,  "Feedback fault",   "",   0, 1, 1},
	{12, SIGNAL_KIND_INPUT,  "Interlock",        "",   0, 1, 1},
	{13, SIGNAL_KIND_INPUT,  "Link",             "",   0, 1, 1},
	{14, SIGNAL_KIND_ANALOG, "Feedback errors",  "err",0, 65535, 1},
	{15, SIGNAL_KIND_OUTPUT, "Relay bus",        "",   0, 1, 1},
	{16, SIGNAL_KIND_OUTPUT, "Relay charge",     "",   0, 1, 1},
	{17, SIGNAL_KIND_OUTPUT, "Relay 3",          "",   0, 1, 1},
	{18, SIGNAL_KIND_OUTPUT, "Relay 4",          "",   0, 1, 1},
	{19, SIGNAL_KIND_OUTPUT, "Fan",              "",   0, 1, 1},
	{20, SIGNAL_KIND_ANALOG, "Bus state",        "",   0, 7, 1},
	{21, SIGNAL_KIND_ANALOG, "Temp 1",           "C",  -500, 1500, 10},
	{22, SIGNAL_KIND_ANALOG, "Temp 2",           "C",  -500, 1500, 10},
	{23, SIGNAL_KIND_ANALOG, "Bus voltage",      "V",  0, 1000, 1},
	{24, SIGNAL_KIND_ANALOG, "Battery voltage",  "V",  0, 1000, 1},
	{25, SIGNAL_KIND_ANALOG, "Battery current",  "A",  0, 1000, 10},
	{26, SIGNAL_KIND_ANALOG, "Driver voltage",   "mV", 0, 30000, 1},
	{27, SIGNAL_KIND_ANALOG, "Primary current",  "A",  0, 1000, 1},
	{28, SIGNAL_KIND_ANALOG, "Average power",    "kW", 0, 1000, 1000},
};

#define HW_SIGNAL_COUNT (sizeof(hw_signals) / sizeof(hw_signals[0]))

static uint8_t signal_meta_pending;
static uint8_t signal_meta_index;
static uint8_t signal_stream_enabled;
static uint32_t signal_stream_next_ms;

static void signal_write_i32(uint8_t *out, int32_t value) {
	uint32_t v = (uint32_t)value;
	out[0] = (uint8_t)v;
	out[1] = (uint8_t)(v >> 8);
	out[2] = (uint8_t)(v >> 16);
	out[3] = (uint8_t)(v >> 24);
}

static int32_t signal_read_value(uint8_t id) {
	switch (id) {
		case 0: return UVLO_Read() ? 1 : 0;
		case 1:
#ifndef SIMULATOR
			return (!(CY_GET_XTND_REG8((void CYFAR *)CYREG_FASTCLK_XMHZ_CSR) & 0x80u)) ? 1 : 0;
#else
			return 0;
#endif
		case 2: return system_fault_Read() ? 1 : 0;
		case 3: return sysfault.uvlo ? 1 : 0;
		case 4: return sysfault.temp1 ? 1 : 0;
		case 5: return sysfault.temp2 ? 1 : 0;
		case 6: return sysfault.fuse ? 1 : 0;
		case 7: return sysfault.charge ? 1 : 0;
		case 8: return sysfault.watchdog ? 1 : 0;
		case 9: return sysfault.eeprom ? 1 : 0;
		case 10: return sysfault.bus_uv ? 1 : 0;
		case 11: return sysfault.feedback ? 1 : 0;
		case 12: return sysfault.interlock ? 1 : 0;
		case 13: return sysfault.link_state ? 1 : 0;
		case 14: return (int32_t)feedback_error_cnt;
		case 15: return relay_read_bus(0) ? 1 : 0;
		case 16: return relay_read_charge_end(0) ? 1 : 0;
		case 17: return Relay3_Read() ? 1 : 0;
		case 18: return Relay4_Read() ? 1 : 0;
		case 19: return Fan_Read() ? 1 : 0;
		case 20: return tt.n.bus_status.value;
		case 21: return tt.n.temp1.value;
		case 22: return tt.n.temp2.value;
		case 23: return tt.n.bus_v.value;
		case 24: return tt.n.batt_v.value;
		case 25: return tt.n.batt_i.value;
		case 26: return tt.n.driver_v.value;
		case 27: return tt.n.primary_i.value;
		case 28: return tt.n.avg_power.value;
		default: return 0;
	}
}

static const TELE *signal_telemetry_source(uint8_t id) {
	switch (id) {
		case 20: return &tt.n.bus_status;
		case 21: return &tt.n.temp1;
		case 22: return &tt.n.temp2;
		case 23: return &tt.n.bus_v;
		case 24: return &tt.n.batt_v;
		case 25: return &tt.n.batt_i;
		case 26: return &tt.n.driver_v;
		case 27: return &tt.n.primary_i;
		case 28: return &tt.n.avg_power;
		default: return NULL;
	}
}

static const char *signal_unit_name(uint8_t unit) {
	return unit <= TT_UNIT_mV ? units[unit] : "";
}

static void signal_send_metadata(void) {
	/* Send a few entries per overlay service pass so a 100 ms task period
	 * still returns the complete table promptly without filling the FIFO. */
	for (uint8_t sent = 0; sent < 8 && signal_meta_index < HW_SIGNAL_COUNT; sent++) {
		const hw_signal_meta_t *meta = &hw_signals[signal_meta_index];
		const TELE *tele = signal_telemetry_source(meta->id);
		const char *name = meta->name;
		const char *unit = meta->unit;
		int32_t min_value = meta->min_value;
		int32_t max_value = meta->max_value;
		int32_t divider = meta->divider;
		if (tele != NULL) {
			min_value = (int32_t)tele->min;
			max_value = (int32_t)tele->max;
			divider = tele->divider ? tele->divider : 1;
			name = tele->name;
			unit = signal_unit_name(tele->unit);
		}
		uint8_t payload[64];
		uint8_t pos = 0;
		payload[pos++] = SIGNAL_RSP_METADATA;
		payload[pos++] = meta->id;
		payload[pos++] = meta->kind;
		signal_write_i32(&payload[pos], min_value); pos += 4;
		signal_write_i32(&payload[pos], max_value); pos += 4;
		signal_write_i32(&payload[pos], divider); pos += 4;
		uint8_t name_len = (uint8_t)strlen(name);
		if (name_len > 24) name_len = 24;
		memcpy(&payload[pos], name, name_len);
		pos += name_len;
		payload[pos++] = 0;
		uint8_t unit_len = (uint8_t)strlen(unit);
		if (unit_len > 8) unit_len = 8;
		memcpy(&payload[pos], unit, unit_len);
		pos += unit_len;
		payload[pos++] = 0;
		if (pos > 255 || !min_queue(MIN_ID_SIGNALS, payload, pos, 0)) break;
		signal_meta_index++;
	}
	if (signal_meta_index >= HW_SIGNAL_COUNT) {
		uint8_t end[2] = {SIGNAL_RSP_METADATA_END, (uint8_t)HW_SIGNAL_COUNT};
		if (min_queue(MIN_ID_SIGNALS, end, sizeof(end), 0)) {
			signal_meta_pending = 0;
		}
	}
}

static void signal_send_values(void) {
	uint8_t payload[2 + HW_SIGNAL_COUNT * 5];
	uint8_t pos = 0;
	payload[pos++] = SIGNAL_RSP_VALUES;
	payload[pos++] = (uint8_t)HW_SIGNAL_COUNT;
	for (uint8_t i = 0; i < HW_SIGNAL_COUNT; i++) {
		payload[pos++] = hw_signals[i].id;
		signal_write_i32(&payload[pos], signal_read_value(hw_signals[i].id));
		pos += 4;
	}
	(void)min_queue(MIN_ID_SIGNALS, payload, pos, 0);
}

static void signal_process_command(uint8_t *payload, uint8_t len) {
	if (len < 1) return;
	if (payload[0] == SIGNAL_CMD_METADATA) {
		signal_meta_pending = 1;
		signal_meta_index = 0;
	} else if (payload[0] == SIGNAL_CMD_STREAM && len >= 2) {
		signal_stream_enabled = payload[1] ? 1 : 0;
		signal_stream_next_ms = 0;
	}
}

void min_signals_service(void) {
	if (signal_meta_pending) {
		signal_send_metadata();
	}
	if (signal_stream_enabled) {
		uint32_t now = min_time_ms();
		if (signal_stream_next_ms == 0 || (int32_t)(now - signal_stream_next_ms) >= 0) {
			signal_send_values();
			signal_stream_next_ms = now + SIGNAL_STREAM_INTERVAL_MS;
		}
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

#define LOCAL_UART_BUFFER_SIZE  250     //bytes
#define FLOW_RETRANSMIT_TICKS 50

#define ITEMS			32								//Stärke des Lowpass-Filters

typedef struct {
	uint8_t i;
	int32_t total;
	int32_t last;
	int32_t samples[ITEMS];
} average_buff;

typedef struct {
    uint32_t id;
    VMS_Block_t block;
} VMS_WIRE_DATA_t;

typedef struct {
    uint32_t id;
    MAPTABLE_HEADER_t header;
} MAP_HEADER_WIRE_DATA_t;

typedef struct {
    //uint8_t id;
    MAPTABLE_ENTRY_t entry;
} MAP_ENTRY_WIRE_DATA_t;

/** In-progress VMS map upload (owned by the MIN task). */
typedef struct {
    MAP_HEADER_WIRE_DATA_t *map_header;
    MAPTABLE_ENTRY_t *map_entries;
    uint8_t n_map_entry;
    uint16_t last_write_index;
} min_vms_upload_t;

static min_vms_upload_t vms_upload;


average_buff sample = {0};

/**
 * @brief Computes moving average for time synchronization
 * @param buffer Pointer to average buffer structure
 * @param new_sample New sample value to add to the filter
 * @return Averaged value (32-sample moving average)
 */
int average (average_buff *buffer, int new_sample){
	buffer->total -= buffer->samples[buffer->i];
	buffer->samples[buffer->i] = new_sample;
	buffer->total += new_sample;
	buffer->i = (buffer->i+1) % ITEMS;
	buffer->last = buffer->total / ITEMS;
	return buffer->last;
}

/**
 * @brief MIN protocol callback - returns available TX buffer space
 * @param port Port number (unused, UART is fixed)
 * @return Number of bytes available in UART TX buffer
 */
uint16_t min_tx_space(uint8_t port){
    return (UART_TX_BUFFER_SIZE - UART_GetTxBufferSize());
}

/**
 * @brief MIN protocol callback - returns available RX buffer space
 * @param port Port number (unused, UART is fixed)
 * @return Number of bytes available in UART RX buffer
 */
uint32_t min_rx_space(uint8_t port){
    return (UART_RX_BUFFER_SIZE - UART_GetRxBufferSize());
}

/**
 * @brief MIN protocol callback - transmit single byte
 * @param port Port number (unused, UART is fixed)
 * @param byte Byte to transmit over UART
 */
void min_tx_byte(uint8_t port, uint8_t byte){
    uart_bytes_tx++;
    UART_PutChar(byte);
}

/**
 * @brief MIN protocol callback - get current system time
 * @return Current time in milliseconds since system start
 */
uint32_t min_time_ms(void){
  return (xTaskGetTickCount() * portTICK_RATE_MS);
}

/**
 * @brief MIN protocol callback - called when protocol reset is detected
 * @param port Port number (unused)
 */
void min_reset(uint8_t port){
    //USBMIDI_1_callbackLocalMidiEvent(0, (uint8_t*)kill_msg);   
    alarm_push(ALM_PRIO_WARN, "COM: MIN reset",ALM_NO_VALUE);
}

/**
 * @brief MIN protocol callback - called before starting frame transmission
 * @param port Port number (unused)
 * @note Simulator-only: marks frame boundary for debugging
 */
void min_tx_start(uint8_t port){
	#ifdef SIMULATOR
	UART_start_frame();
	#endif
}

/**
 * @brief MIN protocol callback - called after finishing frame transmission
 * @param port Port number (unused)
 * @note Simulator-only: marks frame boundary for debugging
 */
void min_tx_finished(uint8_t port){
	#ifdef SIMULATOR
	UART_end_frame();
	#endif
}

/**
 * @brief Time synchronization callback - syncs local clock with remote time
 * @param remote_time Remote system time in milliseconds
 * @note Uses moving average to smooth jitter. Hard reset if drift >1 second.
 */
void time_cb(uint32_t remote_time){
    min_time.remote = remote_time;
    min_time.diff_raw = min_time.remote-l_time;
    min_time.diff = average(&sample,min_time.diff_raw);
    if(min_time.diff>1000 ||min_time.diff<-1000){
        // Large drift - force resync
        clock_set(min_time.remote);
        min_time.resync++;
    }else{
        // Small drift - trim incrementally
        clock_trim(min_time.diff);
    }   
}


uint8_t flow_ctl=1;
static const uint8_t min_stop = 'x';
static const uint8_t min_start = 'o';


struct _socket_info socket_info[NUM_MIN_CON];

/**
 * @brief Process synthesizer control commands (SID/MIDI/OFF)
 * @param min_payload Pointer to command payload (first byte is command)
 * @param len_payload Length of payload in bytes
 */
void process_synth(uint8_t *min_payload, uint8_t len_payload){
    if(len_payload == 0) return;
    len_payload--;
    switch(*min_payload++){
        case SYNTH_CMD_FLUSH:
            if(qSID!=NULL){
                SidProcessor_resetSid();
            }
            break;
        case SYNTH_CMD_SID:
            param.synth=SYNTH_SID;
            callback_SynthFunction(0,0,0);
            break;
        case SYNTH_CMD_MIDI:
            param.synth=SYNTH_MIDI;
            callback_SynthFunction(0,0,0);
            break;
        case SYNTH_CMD_OFF:
            param.synth=SYNTH_OFF;
            callback_SynthFunction(0,0,0);
            break;
  }
}

/**
 * @brief Queue a command frame with string argument
 * @param ctx MIN protocol context
 * @param cmd Command byte
 * @param str String argument (truncated to 39 bytes if longer)
 */
void send_command(struct min_context *ctx, uint8_t cmd, char *str){
    uint8_t len=0;
    uint8_t buf[40];
    buf[0] = cmd;
    len=strlen(str);
    if(len>sizeof(buf)-1)len = sizeof(buf)-1;
    memcpy(&buf[1],str,len);
    min_queue_frame(ctx,MIN_ID_COMMAND,buf,len+1);
}

// Feature transmission counter - counts down from total features to 0
uint8_t transmit_features=0;

/**
 * @brief Process incoming command messages
 * @param command Command byte
 * @param min_payload Pointer to command payload
 * @param len_payload Length of payload in bytes
 */
void min_command(uint8_t command, uint8_t *min_payload, uint8_t len_payload){
	if (min_hs_handle_command(command, min_payload, len_payload)) {
		return;
	}
    switch(command){
        case CMD_LINK:
            if(len_payload < 1) break;
            sysfault.link_state = *min_payload ? pdTRUE : pdFALSE;
            break;
        default:
            alarm_push(ALM_PRIO_INFO, "COM: Unknown command", command);
            break;      
    }
}

struct __event_response {
    uint8_t id;
    uint8_t struct_version;
    uint32_t unique_id[2];
    char udname[16];   
};

typedef struct __event_response event_resonse;


struct __os_info {
    uint8_t struct_version;
    uint32_t free_heap;
};

typedef struct __os_info os_info;

/**
 * @brief Process incoming event messages (fibernet status, device info, etc)
 * @param command Event type
 * @param min_payload Pointer to event payload
 * @param len_payload Length of payload in bytes
 */
void min_event(uint8_t command, uint8_t *min_payload, uint8_t len_payload){
    event_resonse response;
    switch(command){
        case EVENT_GET_INFO:
            response.id = EVENT_GET_INFO;
            response.struct_version = EVENT_STRUCT_VERSION;
            CyGetUniqueId(response.unique_id);
            strncpy(response.udname, configuration.ud_name, sizeof(response.udname));
            response.udname[sizeof(response.udname)-1] = '\0';
            min_send_frame(&min_ctx,MIN_ID_EVENT,(uint8_t*)&response,sizeof(response));
            break;
        case EVENT_ETH_INIT_FAIL:
            alarm_push(ALM_PRIO_INFO, "EVENT: Fibernet ETH init fail", ALM_NO_VALUE);
            break;
        case EVENT_ETH_INIT_DONE:
            alarm_push(ALM_PRIO_INFO, "EVENT: Fibernet ETH init success", ALM_NO_VALUE);
            break;
        case EVENT_ETH_LINK_UP:
            alarm_push(ALM_PRIO_INFO, "EVENT: Fibernet link up", ALM_NO_VALUE);
            break;
        case EVENT_ETH_LINK_DOWN:
            alarm_push(ALM_PRIO_INFO, "EVENT: Fibernet link down", ALM_NO_VALUE);
            break;
        case EVENT_ETH_DHCP_SUCCESS:
            alarm_push(ALM_PRIO_INFO, "EVENT: DHCP success", ALM_NO_VALUE);
            break;
        case EVENT_ETH_DHCP_FAIL:
            alarm_push(ALM_PRIO_INFO, "EVENT: DHCP fail", ALM_NO_VALUE);
            break;
        case EVENT_FS_CARD_CONNECTED:
            alarm_push(ALM_PRIO_INFO, "EVENT: Fibernet SD connected", ALM_NO_VALUE);
            break;
        case EVENT_FS_CARD_REMOVED:
            alarm_push(ALM_PRIO_INFO, "EVENT: Fibernet SD disconnected", ALM_NO_VALUE);
            break;
        default:
           alarm_push(ALM_PRIO_INFO, "COM: Unknown event", command);
           break;
    }
}

#define VMS_WRT_BLOCK      1
#define VMS_WRT_MAP_HEADER 2
#define VMS_WRT_MAP_DATA   3
#define VMS_WRT_FLUSH      4
#define VMS_CMD_READBACK   0x10
#define VMS_WIRE_SIZE (sizeof(VMS_WIRE_DATA_t))

#define VMS_RB_BLOCKS 0
#define VMS_RB_MAPS   1
#define VMS_RB_FLUSH  2

static uint8_t vms_readback_active;
static uint8_t vms_readback_phase;
static uint32_t vms_readback_block;
static uint32_t vms_readback_block_count;
static uint8_t *vms_readback_map;
static uint8_t vms_readback_entry;
static uint8_t vms_readback_header_sent;
static uint32_t vms_readback_last_service_ms;

#define VMS_RB_FRAMES_PER_SERVICE 4U
#define VMS_RB_SERVICE_MIN_INTERVAL_MS 50U

static void vms_readback_start(void) {
	if (vms_upload.map_header != NULL) {
		alarm_push(ALM_PRIO_WARN, "COM: VMS upload in progress", 0);
		return;
	}
	vms_readback_block_count = nvm_get_blk_cnt((const VMS_Block_t *)NVM_blocks);
	vms_readback_block = 1;
	vms_readback_map = (uint8_t *)NVM_mapMem;
	vms_readback_entry = 0;
	vms_readback_header_sent = 0;
	vms_readback_phase = vms_readback_block_count ? VMS_RB_BLOCKS : VMS_RB_MAPS;
	vms_readback_last_service_ms = 0;
	vms_readback_active = 1;
}

static uint8_t vms_readback_step(void) {
	uint8_t packet[1 + sizeof(VMS_WIRE_DATA_t)];
	uintptr_t map_end = (uintptr_t)NVM_mapMem + MAPMEM_SIZE;

	if (vms_readback_phase == VMS_RB_BLOCKS) {
		if (vms_readback_block > vms_readback_block_count) {
			vms_readback_phase = VMS_RB_MAPS;
			return 1;
		}
		VMS_WIRE_DATA_t wire;
		memset(&wire, 0, sizeof(wire));
		wire.id = vms_readback_block;
		memcpy(&wire.block, &NVM_blocks[vms_readback_block], sizeof(VMS_Block_t));
		packet[0] = VMS_WRT_BLOCK;
		memcpy(&packet[1], &wire, sizeof(wire));
		if (!min_queue(MIN_ID_VMS, packet, 1 + sizeof(wire), 0)) return 0;
		vms_readback_block++;
		return 1;
	}

	if (vms_readback_phase == VMS_RB_MAPS) {
		MAPTABLE_HEADER_t *map = (MAPTABLE_HEADER_t *)vms_readback_map;
		if ((uintptr_t)map + sizeof(MAPTABLE_HEADER_t) > map_end ||
		    map->listEntries == 0 || map->listEntries == 0xff) {
			vms_readback_phase = VMS_RB_FLUSH;
			return 1;
		}
		if (!vms_readback_header_sent) {
			MAP_HEADER_WIRE_DATA_t wire;
			memset(&wire, 0, sizeof(wire));
			memcpy(&wire.header, map, sizeof(MAPTABLE_HEADER_t));
			packet[0] = VMS_WRT_MAP_HEADER;
			memcpy(&packet[1], &wire, sizeof(wire));
			if (!min_queue(MIN_ID_VMS, packet, 1 + sizeof(wire), 0)) return 0;
			vms_readback_header_sent = 1;
			return 1;
		}
		if (vms_readback_entry < map->listEntries) {
			if ((uintptr_t)map + sizeof(MAPTABLE_HEADER_t) +
			    (vms_readback_entry + 1) * sizeof(MAPTABLE_ENTRY_t) > map_end) {
				vms_readback_phase = VMS_RB_FLUSH;
				return 1;
			}
			packet[0] = VMS_WRT_MAP_DATA;
			memcpy(&packet[1], MAPPER_ENTRY_FROM_HEADER(map, vms_readback_entry), sizeof(MAPTABLE_ENTRY_t));
			if (!min_queue(MIN_ID_VMS, packet, 1 + sizeof(MAPTABLE_ENTRY_t), 0)) return 0;
			vms_readback_entry++;
			return 1;
		}
		vms_readback_map += sizeof(MAPTABLE_HEADER_t) +
			((uint32_t)map->listEntries * sizeof(MAPTABLE_ENTRY_t));
		vms_readback_entry = 0;
		vms_readback_header_sent = 0;
		return 1;
	}

	if (vms_readback_phase == VMS_RB_FLUSH) {
		packet[0] = VMS_WRT_FLUSH;
		if (min_queue(MIN_ID_VMS, packet, 1, 0)) {
			vms_readback_active = 0;
			return 1;
		}
	}
	return 0;
}

void min_vms_readback_service(void) {
	if (!vms_readback_active) return;
	uint32_t now = min_time_ms();
	if (vms_readback_last_service_ms != 0 &&
	    (uint32_t)(now - vms_readback_last_service_ms) < VMS_RB_SERVICE_MIN_INTERVAL_MS) {
		return;
	}
	vms_readback_last_service_ms = now;
	for (uint8_t i = 0; i < VMS_RB_FRAMES_PER_SERVICE && vms_readback_active; i++) {
		if (!vms_readback_step()) break;
	}
}

/**
 * @brief Process VMS (Voice Memory System) data writes to EEPROM
 * @param min_payload Pointer to VMS command payload
 * @param len_payload Length of payload in bytes
 * 
 * Handles multi-packet VMS transfers:
 * - VMS_WRT_BLOCK: Write individual VMS audio blocks
 * - VMS_WRT_MAP_HEADER: Receive map table header, allocate buffers
 * - VMS_WRT_MAP_DATA: Accumulate map entries, write when complete
 * - VMS_WRT_FLUSH: Finalize EEPROM writes and cleanup buffers
 */
static void min_vms_free_buffers(void){
    if(vms_upload.map_entries != NULL){
        vPortFree(vms_upload.map_entries);
        vms_upload.map_entries = NULL;
    }
    if(vms_upload.map_header != NULL){
        vPortFree(vms_upload.map_header);
        vms_upload.map_header = NULL;
    }
    vms_upload.n_map_entry = 0;
}

static void min_vms_discard(void){
    min_vms_free_buffers();
    vms_upload.last_write_index = 0;
    nvm_discard();
}

static void min_vms_finish(void){
    vms_upload.last_write_index = 0;
    if(!nvm_flush()){
        alarm_push(ALM_PRIO_WARN, "COM: VMS flash flush failed", 0);
    }
    min_vms_free_buffers();
}

void min_vms(uint8_t *min_payload, uint8_t len_payload){
    if(len_payload == 0) return;
    
    uint8_t packet_type = *min_payload;
    min_payload++;
    len_payload--;
    
    switch (packet_type){
        case VMS_CMD_READBACK:
            vms_readback_start();
            break;
        case VMS_WRT_BLOCK: {
            if(len_payload < VMS_WIRE_SIZE || (len_payload % VMS_WIRE_SIZE) != 0){
                alarm_push(ALM_PRIO_WARN, "COM: Malformed block write", len_payload);
                return;
            }
            
            //convert wire byte to vms stuff
            VMS_WIRE_DATA_t * data = (VMS_WIRE_DATA_t *) min_payload;
            if(data->id >= (BLOCKMEM_SIZE / sizeof(VMS_Block_t))){
                alarm_push(ALM_PRIO_WARN, "COM: VMS block ID out of range", data->id);
                return;
            }
            if(!nvm_write_buffer(MAPMEM_SIZE + (sizeof(VMS_Block_t) * (data->id)), (uint8_t*) &(data->block), sizeof(VMS_Block_t))){
                alarm_push(ALM_PRIO_WARN, "COM: VMS block write failed", data->id);
            }
            
            break;
        }
        case VMS_WRT_MAP_HEADER:
            if(len_payload < sizeof(MAP_HEADER_WIRE_DATA_t)){
                alarm_push(ALM_PRIO_WARN, "COM: Malformed map header", len_payload);
                return;
            }
            
            //A new header starts a new map: drop any incomplete previous upload.
            min_vms_free_buffers();
            vms_upload.map_header = pvPortMalloc(sizeof(MAP_HEADER_WIRE_DATA_t));
            if(vms_upload.map_header == NULL){
                alarm_push(ALM_PRIO_CRITICAL, "COM: VMS map header allocation failed", 0);
                return;
            }
            memcpy(vms_upload.map_header, min_payload, sizeof(MAP_HEADER_WIRE_DATA_t));
            
            if (vms_upload.map_header->header.listEntries != 0) {
                vms_upload.map_entries = pvPortMalloc(sizeof(MAPTABLE_ENTRY_t) * vms_upload.map_header->header.listEntries);
                if(vms_upload.map_entries == NULL){
                    vPortFree(vms_upload.map_header);
                    vms_upload.map_header = NULL;
                    alarm_push(ALM_PRIO_CRITICAL, "COM: VMS map allocation failed", 0);
                    return;
                }
            } else {
                if(((uint32_t)vms_upload.last_write_index + sizeof(MAPTABLE_HEADER_t)) <= MAPMEM_SIZE){
                    if(!nvm_write_buffer(vms_upload.last_write_index, (uint8_t*)&(vms_upload.map_header->header), sizeof(MAPTABLE_HEADER_t))){
                        alarm_push(ALM_PRIO_WARN, "COM: VMS map header write failed", vms_upload.last_write_index);
                    }else{
                        vms_upload.last_write_index += sizeof(MAPTABLE_HEADER_t);
                    }
                }else{
                    alarm_push(ALM_PRIO_WARN, "COM: VMS map table full", vms_upload.last_write_index);
                }
                vPortFree(vms_upload.map_header);
                vms_upload.map_header = NULL;
            }
            vms_upload.n_map_entry = 0;
            break;
        case VMS_WRT_MAP_DATA:
            if(vms_upload.map_header != NULL && vms_upload.map_entries != NULL){
                if(len_payload < sizeof(MAP_ENTRY_WIRE_DATA_t)){
                    alarm_push(ALM_PRIO_WARN, "COM: Malformed map entry", len_payload);
                    return;
                }
                if(vms_upload.n_map_entry >= vms_upload.map_header->header.listEntries){
                    alarm_push(ALM_PRIO_WARN, "COM: Too many VMS map entries", vms_upload.n_map_entry);
                    return;
                }
                
                //copy the data 
                MAP_ENTRY_WIRE_DATA_t * map_entry = (MAP_ENTRY_WIRE_DATA_t*) min_payload;
                memcpy(&vms_upload.map_entries[vms_upload.n_map_entry], &(map_entry->entry), sizeof(MAPTABLE_ENTRY_t));
                vms_upload.n_map_entry++;
                
                if(vms_upload.n_map_entry == vms_upload.map_header->header.listEntries){
                    uint32_t map_size = sizeof(MAPTABLE_HEADER_t) + ((uint32_t)sizeof(MAPTABLE_ENTRY_t) * vms_upload.map_header->header.listEntries);
                    if(((uint32_t)vms_upload.last_write_index + map_size) <= MAPMEM_SIZE){
                        if(!nvm_write_buffer(vms_upload.last_write_index, (uint8_t*)&(vms_upload.map_header->header), sizeof(MAPTABLE_HEADER_t))){
                            alarm_push(ALM_PRIO_WARN, "COM: VMS map header write failed", vms_upload.last_write_index);
                        }else{
                            vms_upload.last_write_index += sizeof(MAPTABLE_HEADER_t);
                            if(!nvm_write_buffer(vms_upload.last_write_index, (uint8_t*)vms_upload.map_entries, map_size - sizeof(MAPTABLE_HEADER_t))){
                                alarm_push(ALM_PRIO_WARN, "COM: VMS map data write failed", vms_upload.last_write_index);
                            }else{
                                vms_upload.last_write_index += map_size - sizeof(MAPTABLE_HEADER_t);
                            }
                        }
                    }else{
                        alarm_push(ALM_PRIO_WARN, "COM: VMS map table full", vms_upload.last_write_index);
                    }
                    
                    min_vms_free_buffers();
                }
            }else{
                alarm_push(ALM_PRIO_WARN, "COM: Malformed map write", len_payload);
            }
            break;
        case VMS_WRT_FLUSH:
            min_vms_finish();
            break;
        default:
            break;
    }
}

/**
 * @brief Main MIN protocol frame dispatcher
 * @param min_id MIN frame ID (channel 0-9, or protocol ID)
 * @param min_payload Pointer to frame payload
 * @param len_payload Length of payload in bytes
 * @param port Port number (unused, always UART)
 * 
 * Routes incoming MIN frames to appropriate handlers:
 * - 0-9: Terminal/CLI data for socket connections
 * - MIN_ID_MIDI/SID: Audio synthesis data
 * - MIN_ID_WD: Watchdog and time sync
 * - MIN_ID_COMMAND/EVENT: Control messages
 * - MIN_ID_VMS: Voice Memory System uploads
 */
void min_application_handler(uint8_t min_id, uint8_t *min_payload, uint8_t len_payload, uint8_t port)
{
	if (!min_hs_is_established()) {
		if (!(min_id == MIN_ID_COMMAND && len_payload >= 1 && min_hs_is_control(min_payload[0]))) {
			min_hs_send_required();
			return;
		}
	}

    if(min_id==debug_id && debug_port!=NULL){
        xSemaphoreTake(((port_str*)debug_port)->term_block, 100);
        (*debug_port->print)(debug_port->port, NULL, min_payload, len_payload);
        xSemaphoreGive(((port_str*)debug_port)->term_block);
    }
    
    switch(min_id){
        case 0 ... 9:
            if(min_id>(NUM_MIN_CON-1)) return;
            if(socket_info[min_id].socket==SOCKET_DISCONNECTED) return;
            xStreamBufferSend(min_port[min_id].rx,min_payload, len_payload,1);
            return;
        case MIN_ID_MIDI:
            process_midi(min_payload,len_payload);     
            return;
        case MIN_ID_SID:
            process_min_sid(min_payload, len_payload);
            return;
        case MIN_ID_WD:
                if(len_payload==4){
                    int32_t ind = 0;
                    min_time.remote = buffer_get_uint32(min_payload, &ind);
                    time_cb(min_time.remote);
                }
                WD_reset();
            return;
        case MIN_ID_SOCKET: {
            if(len_payload < 2) return;
            uint8_t socket_index = min_payload[0];
            if(socket_index > (NUM_MIN_CON-1)) return;
            socket_info[socket_index].socket = min_payload[1];
            uint8_t info_len = len_payload - 2;
            if(info_len > (sizeof(socket_info[0].info) - 1)) info_len = sizeof(socket_info[0].info) - 1;
            memcpy(socket_info[socket_index].info,(char*)min_payload+2,info_len);
            socket_info[socket_index].info[info_len] = '\0';
            if(socket_info[socket_index].socket==SOCKET_CONNECTED){
                if(!transmit_features){
                    transmit_features=sizeof(version)/sizeof(char*);
                }
            }else{
                min_port[socket_index].term_mode = PORT_TERM_VT100;    
                stop_overlay_task(min_handle[socket_index]);   

                //The last host left: cancel any incomplete VMS flash upload.
                uint8_t any_connected = 0;
                for(uint8_t i=0;i<NUM_MIN_CON;i++){
                    if(socket_info[i].socket==SOCKET_CONNECTED){
                        any_connected = 1;
                        break;
                    }
                }
                if(!any_connected){
                    min_vms_discard();
                    vms_readback_active = 0;
                    signal_stream_enabled = 0;
                    /* The last CLI socket represents the host session. Close the
                     * MIN handshake with it so the next client must renegotiate. */
                    if(min_hs_is_established()){
                        min_hs_reset();
                        min_hs_last_required_ms = 0;
                        min_hs_send_required();
                    }
                }
            }
            return;
        }
        case MIN_ID_SYNTH:
            if(len_payload < 1) return;
            process_synth(min_payload,len_payload);
            return;
        case MIN_ID_COMMAND:
            if(len_payload<1) return;
            len_payload--;
            min_command(min_payload[0], &min_payload[1], len_payload);
            return;
        case MIN_ID_EVENT:
            if(len_payload < 1) return;
            len_payload--;
            min_event(min_payload[0], &min_payload[1], len_payload);
            return;
        case MIN_ID_ALARM:
            if(len_payload < 5) return;
            alarm_push_c(min_payload[0],(char*)&min_payload[5],len_payload-5,min_payload[1] | (min_payload[2] << 8) | (min_payload[3] << 16) | (min_payload[4] << 24));
            return;
        case MIN_ID_DEBUG:
       
            return;
        case MIN_ID_VMS:
            min_vms(min_payload, len_payload);
            return;
        case MIN_ID_SIGNALS:
            signal_process_command(min_payload, len_payload);
            return;
        default:
            break; 
    }
    if(min_id!=debug_id){
        alarm_push(ALM_PRIO_INFO, "COM: Unknown MIN ID", min_id);
    }
}

/**
 * @brief Poll UART for received bytes and process MIN protocol
 * 
 * Called regularly from main task loop. Reads all available bytes from
 * UART RX buffer, feeds them to MIN decoder, and polls MIN state machine.
 */
void poll_UART(){
    uint16_t bytes = UART_GetRxBufferSize();
    if(bytes){
        LED_com_Write(LED_ON);
        uart_bytes_rx+=bytes;
        while(bytes){
            min_rx_byte(&min_ctx, UART_GetByte());
            bytes--;
        }
    }
	min_poll(&min_ctx, NULL, 0);
	min_hs_poll();
    
}

/**
 * @brief Send command frame immediately (without queueing)
 * @param ctx MIN protocol context
 * @param cmd Command byte
 * @param str String argument (truncated to 39 bytes if longer)
 * @note Does NOT use semaphore protection - use during initialization only
 */
void send_command_wq(struct min_context *ctx, uint8_t cmd, char *str){
    uint8_t len=0;
    uint8_t buf[40];
    buf[0] = cmd;
    len=strlen(str);
    if(len>sizeof(buf)-1)len = sizeof(buf)-1;
    memcpy(&buf[1],str,len);
    min_send_frame(ctx,MIN_ID_COMMAND,buf,len+1);
}

/**
 * @brief Reset SID flow control to stopped state
 * @note Thread-safe: protected by min_Semaphore
 */
void min_reset_flow(void){
    if(xSemaphoreTake(min_Semaphore, portMAX_DELAY)){
        flow_ctl=0;
        xSemaphoreGive(min_Semaphore);
    }
}

/**
 * @brief Queue a MIN frame for transmission (thread-safe)
 * @param id MIN frame ID
 * @param data Pointer to frame payload
 * @param len Length of payload in bytes
 * @param ticks Timeout in FreeRTOS ticks to wait for semaphore
 * @return pdTRUE on success, pdFAIL if queue full or semaphore timeout
 */
uint8_t min_queue(uint8_t id, uint8_t *data, uint8_t len, TickType_t ticks){
    if(min_queue_has_space_for_frame(&min_ctx,len)== false) return pdFAIL;
    
    if(xSemaphoreTake(min_Semaphore,ticks)){
        uint8_t ret = min_queue_frame(&min_ctx,id,data,len);      
        xSemaphoreGive(min_Semaphore);
        return ret;   
    }else{
        return pdFAIL;
    }      
}

/**
 * @brief Send a MIN frame immediately (thread-safe)
 * @param id MIN frame ID
 * @param data Pointer to frame payload
 * @param len Length of payload in bytes
 * @param ticks Timeout in FreeRTOS ticks to wait for semaphore
 * @return pdTRUE on success, pdFAIL on semaphore timeout
 * @note Bypasses queue, sends immediately. Use for time-critical data.
 */
uint8_t min_send(uint8_t id, uint8_t *data, uint8_t len, TickType_t ticks){
    if(xSemaphoreTake(min_Semaphore,ticks)){
        min_send_frame(&min_ctx,id,data,len);      
        xSemaphoreGive(min_Semaphore);
        return pdTRUE;   
    }else{
        return pdFAIL;
    }      
}


/* `#END` */
/* ------------------------------------------------------------------------ */
/**
 * @brief MIN protocol task - handles UART communication and MIN framing
 * @param pvParameters Task parameters (unused)
 * 
 * Main responsibilities:
 * - Poll UART for incoming data and decode MIN frames
 * - Transmit queued MIN frames from terminal/CLI tasks
 * - Handle SID audio flow control (stop/start messages)
 * - Transmit feature list on socket connection
 * - Maintain MIN protocol state machine
 */
void tsk_min_TaskProc(void *pvParameters) {
	/*
	 * Add and initialize local variables that are allocated on the Task stack
	 * the the section below.
	 */
	/* `#START TASK_VARIABLES` */
    
    uint8_t buffer[LOCAL_UART_BUFFER_SIZE];
    uint8_t bytes_cnt=0;
    
    
   

	/* `#END` */
	/*
	 * Add the task initialzation code in the below merge region to be included
	 * in the task.
	 */
	/* `#START TASK_INIT_CODE` */
    

    // Init MIN Protocol
    if (!min_init_context(&min_ctx, 0)) {
        alarm_push(ALM_PRIO_CRITICAL, "MIN CRC LUT corrupt", 0);
    }
	min_hs_init();
    
    for(uint8_t i=0;i<NUM_MIN_CON;i++){
        socket_info[i].socket=SOCKET_DISCONNECTED;   
        socket_info[i].old_state=SOCKET_DISCONNECTED;
        socket_info[i].info[0] = '\0';
    }
    
        
	/* `#END` */
    uint8_t i=0;
    uint16_t bytes_waiting=0;
    
    uint32_t next_sid_flow = 0;
    alarm_push(ALM_PRIO_INFO, "TASK: MIN started", ALM_NO_VALUE);
    
    xSemaphoreGive(min_Semaphore);
    
    send_command_wq(&min_ctx,CMD_HELLO_WORLD, configuration.ud_name);
    
	for (;;) {
     
        if(xSemaphoreTake(min_Semaphore,100)){
            bytes_waiting=UART_GetRxBufferSize();
            
            if(transmit_features){
                uint8_t temp=(sizeof(version)/sizeof(char*))-transmit_features;
                min_queue_frame(&min_ctx, MIN_ID_FEATURE, (uint8_t*)version[temp],strlen(version[temp]));  
                transmit_features--;
            }
            
            if((param.synth==SYNTH_SID || param.synth==SYNTH_SID_QCW) && (qSID != NULL)){
                UBaseType_t sid_space = uxQueueSpacesAvailable(qSID);
                if(sid_space < 30 && flow_ctl){
                    min_queue_frame(&min_ctx, MIN_ID_MIDI, (uint8_t*)&min_stop,1);
                    flow_ctl=0;
                }else if(sid_space > 45 && !flow_ctl){ //
                    min_queue_frame(&min_ctx, MIN_ID_MIDI, (uint8_t*)&min_start,1);
                    flow_ctl=1;
                }else if(sid_space > 59){
                    TickType_t now = xTaskGetTickCount();
                    if(now > next_sid_flow){
                        next_sid_flow = now + FLOW_RETRANSMIT_TICKS;
                        min_send_frame(&min_ctx, MIN_ID_MIDI, (uint8_t*)&min_start,1);
                        flow_ctl=1;
                    }
                }
            }
        
            //Service the wire once per cycle, not once per socket.
            poll_UART();
            for(i=0;i<NUM_MIN_CON;i++){
                if(socket_info[i].socket!=SOCKET_DISCONNECTED){   
                    uint16_t eth_bytes=xStreamBufferBytesAvailable(min_port[i].tx);
                    if(eth_bytes){
                        bytes_waiting+=eth_bytes;
                        if(eth_bytes>LOCAL_UART_BUFFER_SIZE) eth_bytes = LOCAL_UART_BUFFER_SIZE;
                        if(min_queue_has_space_for_frame(&min_ctx,eth_bytes)){
                            bytes_cnt = xStreamBufferReceive(min_port[i].tx, buffer, eth_bytes, 0);
                            if(bytes_cnt){
                                min_queue_frame(&min_ctx,i,buffer,bytes_cnt);
                            }
                        }
                    }
                }
                
            }
            xSemaphoreGive(min_Semaphore);
            if(bytes_waiting==0){
                vTaskDelay(2);
            }
        }
        
		/* `#END` */
	}
}
/* ------------------------------------------------------------------------ */
/**
 * @brief Initialize and start the MIN protocol task
 * 
 * Called during system startup. Initializes UART hardware, creates binary
 * semaphore for thread-safe access, and creates the MIN service task.
 */
void tsk_min_Start(void) {
	/*
	 * Insert task global memeory initialization here. Since the OS does not
	 * initialize ANY global memory, execute the initialization here to make
	 * sure that your task data is properly 
	 */
	/* `#START TASK_GLOBAL_INIT` */

	/* `#END` */
    UART_Start();
    
    min_Semaphore = xSemaphoreCreateBinary();
    
	if (tsk_min_initVar != 1) {
		/*
	 	* Create the task and then leave. When FreeRTOS starts up the scheduler
	 	* will call the task procedure and start execution of the task.
	 	*/
		xTaskCreate(tsk_min_TaskProc, "MIN-Svc", STACK_MIN, NULL, PRIO_UART, &tsk_min_TaskHandle);
		tsk_min_initVar = 1;
	}
}
/* ------------------------------------------------------------------------ */
/* ======================================================================== */
/* [] END OF FILE */
