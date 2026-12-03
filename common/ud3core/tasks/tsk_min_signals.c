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
 * @file tsk_min_signals.c
 * @brief Hardware signal metadata and state streaming over MIN.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>
#include <string.h>

#include "tsk_min_signals.h"
#include "tsk_min.h"
#include "tsk_fault.h"
#include "tsk_analog.h"
#include "telemetry.h"
#include "helper/teslaterm.h"
#include "min_id.h"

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

void min_signals_process_command(uint8_t *payload, uint8_t len) {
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


void min_signals_session_reset(void) {
	signal_stream_enabled = 0;
}
