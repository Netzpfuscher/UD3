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
 * @file tsk_min_telemetry.c
 * @brief Registrable telemetry stream over MIN.
 *
 * Metadata describes every registered value. A metadata entry contains the
 * value ID, the value frame ID, the byte offset within that frame, the wire
 * type, its size, a divider and name/unit strings. Value frames are
 * [0x82, frame_id, data...]; offsets are relative to the first data byte.
 */

#include "cyapicallbacks.h"
#include <cytypes.h>
#include <string.h>

#include "tsk_min_telemetry.h"
#include "tsk_min.h"
#include "min_id.h"
#include "telemetry.h"
#include "helper/teslaterm.h"
#include "alarmevent.h"

#define TELEM_CMD_METADATA 1
#define TELEM_CMD_STREAM   2
#define TELEM_RSP_METADATA 0x80
#define TELEM_RSP_META_END 0x81
#define TELEM_RSP_VALUES   0x82
#define TELEM_RSP_RANGE    0x83

#define TELEM_STREAM_INTERVAL_MS 100U
/* Keep a margin below the MIN payload limit; the frame header uses two bytes. */
#define TELEM_FRAME_MAX_DATA 180U
#define TELEM_NAME_MAX 31U
#define TELEM_UNIT_MAX 31U
#define TELEM_META_PER_SERVICE 4U

static min_telemetry_entry_t *telemetry_head;
static min_telemetry_entry_t *telemetry_tail;
static uint8_t telemetry_count;
static uint8_t telemetry_frame_count;
static uint8_t telemetry_current_frame;
static uint8_t telemetry_current_offset;
static uint8_t telemetry_frame_lengths[256];
static uint8_t telemetry_meta_pending;
static uint8_t telemetry_meta_index;
static uint8_t telemetry_stream_enabled;
static uint8_t telemetry_restart_after_metadata;
static uint32_t telemetry_next_stream_ms;
static uint8_t telemetry_initialized;
static min_telemetry_entry_t *telemetry_pending_unregister;

static uint8_t telemetry_type_size(min_telemetry_type_t type) {
	switch (type) {
		case MIN_TELEMETRY_U8:
		case MIN_TELEMETRY_I8: return 1;
		case MIN_TELEMETRY_U16:
		case MIN_TELEMETRY_I16: return 2;
		case MIN_TELEMETRY_U32:
		case MIN_TELEMETRY_I32:
		case MIN_TELEMETRY_FLOAT: return 4;
		default: return 0;
	}
}

static void telemetry_write_i32(uint8_t *out, int32_t value) {
	uint32_t v = (uint32_t)value;
	out[0] = (uint8_t)v;
	out[1] = (uint8_t)(v >> 8);
	out[2] = (uint8_t)(v >> 16);
	out[3] = (uint8_t)(v >> 24);
}

static uint8_t telemetry_copy_value(const min_telemetry_entry_t *entry, uint8_t *out) {
	if (entry->value == NULL) {
		memset(out, 0, entry->size);
		return entry->size;
	}
	if (entry->type <= MIN_TELEMETRY_FLOAT) {
		/* The target is little-endian on both firmware and simulator; copy the
		 * variable representation without requiring an aligned destination. */
		memcpy(out, entry->value, entry->size);
	} else if (entry->type == MIN_TELEMETRY_STRING) {
		/* Send up to the first NUL and zero-pad the remaining capacity. */
		const uint8_t *src = (const uint8_t *)entry->value;
		uint8_t length = 0;
		while (length < entry->size && src[length] != 0) length++;
		memcpy(out, src, length);
		memset(&out[length], 0, entry->size - length);
	} else {
		memcpy(out, entry->value, entry->size);
	}
	return entry->size;
}

static min_telemetry_entry_t *telemetry_register_entry(const char *name, min_telemetry_type_t type,
	const char *unit, int32_t divider, int32_t min, int32_t max, const void *value, uint16_t size) {
	if (telemetry_count >= 255) return NULL;
	if (size == 0 || size > TELEM_FRAME_MAX_DATA) return NULL;

	uint8_t frame = telemetry_current_frame;
	uint8_t offset = telemetry_current_offset;
	if ((uint16_t)offset + size > TELEM_FRAME_MAX_DATA) {
		if (frame >= 254) return NULL;
		frame++;
		offset = 0;
	}

	min_telemetry_entry_t *entry = pvPortMalloc(sizeof(*entry));
	if (entry == NULL) {
		alarm_push(ALM_PRIO_WARN, "COM: Telemetry registration failed", telemetry_count);
		return NULL;
	}
	memset(entry, 0, sizeof(*entry));
	entry->id = telemetry_count++;
	entry->frame_id = frame;
	entry->offset = offset;
	entry->size = (uint8_t)size;
	entry->type = type;
	entry->name = name ? name : "";
	entry->unit = unit ? unit : "";
	entry->divider = divider ? divider : 1;
	entry->min = min;
	entry->max = max;
	entry->value = value;

	if (telemetry_tail == NULL) {
		telemetry_head = entry;
	} else {
		telemetry_tail->next = entry;
	}
	telemetry_tail = entry;

	telemetry_current_frame = frame;
	telemetry_current_offset = offset + size;
	telemetry_frame_lengths[frame] = telemetry_current_offset;
	telemetry_frame_count = frame + 1;
	return entry;
}

min_telemetry_entry_t *min_telemetry_register(const char *name, min_telemetry_type_t type,
	const char *unit, int32_t divider, int32_t min, int32_t max, const void *value) {
	uint8_t size = telemetry_type_size(type);
	if (size == 0) return NULL;
	return telemetry_register_entry(name, type, unit, divider, min, max, value, size);
}

min_telemetry_entry_t *min_telemetry_register_string(const char *name, const char *unit,
	const char *value, uint16_t size) {
	return telemetry_register_entry(name, MIN_TELEMETRY_STRING, unit, 1, 0, 0, value, size);
}

min_telemetry_entry_t *min_telemetry_register_buffer(const char *name, const char *unit,
	const void *value, uint16_t size) {
	return telemetry_register_entry(name, MIN_TELEMETRY_BUFFER, unit, 1, 0, 0, value, size);
}

static uint8_t telemetry_remove(min_telemetry_entry_t *entry) {
	min_telemetry_entry_t *previous = NULL;
	min_telemetry_entry_t *current = telemetry_head;
	while (current != NULL && current != entry) {
		previous = current;
		current = current->next;
	}
	if (current == NULL) return 0;

	if (previous == NULL) {
		telemetry_head = current->next;
	} else {
		previous->next = current->next;
	}
	if (telemetry_tail == current) {
		telemetry_tail = previous;
	}
	vPortFree(current);
	return 1;
}

static void telemetry_relayout(void) {
	uint8_t frame = 0;
	uint8_t offset = 0;
	uint8_t count = 0;
	memset(telemetry_frame_lengths, 0, sizeof(telemetry_frame_lengths));
	for (min_telemetry_entry_t *entry = telemetry_head; entry != NULL; entry = entry->next) {
		if ((uint16_t)offset + entry->size > TELEM_FRAME_MAX_DATA) {
			frame++;
			offset = 0;
		}
		entry->id = count++;
		entry->frame_id = frame;
		entry->offset = offset;
		offset += entry->size;
		telemetry_frame_lengths[frame] = offset;
	}
	telemetry_count = count;
	telemetry_current_frame = frame;
	telemetry_current_offset = offset;
	telemetry_frame_count = count ? frame + 1 : 0;
}

static const char *telemetry_unit_name(uint8_t unit) {
	switch (unit) {
		case TT_UNIT_V: return "V";
		case TT_UNIT_A: return "A";
		case TT_UNIT_W: return "W";
		case TT_UNIT_Hz: return "Hz";
		/* UTF-8 degree sign; the wire format carries arbitrary UTF-8 strings. */
		case TT_UNIT_C: return "\xC2\xB0" "C";
		case TT_UNIT_kW: return "kW";
		case TT_UNIT_RPM: return "RPM";
		case TT_UNIT_PERCENT: return "%";
		case TT_UNIT_mV: return "mV";
		default: return "";
	}
}

uint8_t min_telemetry_unregister(min_telemetry_entry_t *entry) {
	if (entry == NULL || telemetry_pending_unregister != NULL) return 0;
	taskENTER_CRITICAL();
	if (telemetry_pending_unregister != NULL) {
		taskEXIT_CRITICAL();
		return 0;
	}
	telemetry_pending_unregister = entry;
	taskEXIT_CRITICAL();
	return 1;
}

uint8_t min_telemetry_set_range(min_telemetry_entry_t *entry, int32_t min, int32_t max) {
	if (entry == NULL || entry->type > MIN_TELEMETRY_FLOAT || (entry->min == min && entry->max == max)) {
		return 0;
	}
	entry->min = min;
	entry->max = max;
	uint8_t packet[10];
	packet[0] = TELEM_RSP_RANGE;
	packet[1] = entry->id;
	telemetry_write_i32(&packet[2], min);
	telemetry_write_i32(&packet[6], max);
	(void)min_queue(MIN_ID_TELEMETRY, packet, sizeof(packet), 0);
	return 1;
}

void min_telemetry_refresh_tt_ranges(void) {
	for (uint8_t i = 0; i < N_TELE; i++) {
		for (min_telemetry_entry_t *entry = telemetry_head; entry != NULL; entry = entry->next) {
			if (entry->name == tt.a[i].name || strcmp(entry->name, tt.a[i].name) == 0) {
				min_telemetry_set_range(entry, (int32_t)tt.a[i].min, (int32_t)tt.a[i].max);
				break;
			}
		}
	}
}

void min_telemetry_init(void) {
	if (telemetry_initialized) return;
	telemetry_initialized = 1;
	for (uint8_t i = 0; i < N_TELE; i++) {
		const TELE *item = &tt.a[i];
		min_telemetry_register(item->name, MIN_TELEMETRY_I32, telemetry_unit_name(item->unit),
			item->divider, (int32_t)item->min, (int32_t)item->max, &item->value);
	}
}

static min_telemetry_entry_t *telemetry_entry_at(uint8_t index) {
	min_telemetry_entry_t *entry = telemetry_head;
	while (entry != NULL && entry->id != index) {
		entry = entry->next;
	}
	return entry;
}

static void telemetry_send_metadata(void) {
	uint8_t sent = 0;
	while (telemetry_meta_pending && telemetry_meta_index < telemetry_count && sent < TELEM_META_PER_SERVICE) {
		min_telemetry_entry_t *entry = telemetry_entry_at(telemetry_meta_index);
		if (entry == NULL) {
			telemetry_meta_pending = 0;
			return;
		}
		uint8_t payload[96];
		uint8_t pos = 0;
		payload[pos++] = TELEM_RSP_METADATA;
		payload[pos++] = entry->id;
		payload[pos++] = entry->frame_id;
		payload[pos++] = entry->offset;
		payload[pos++] = (uint8_t)entry->type;
		payload[pos++] = entry->size;
		telemetry_write_i32(&payload[pos], entry->divider); pos += 4;
		telemetry_write_i32(&payload[pos], entry->min); pos += 4;
		telemetry_write_i32(&payload[pos], entry->max); pos += 4;

		uint8_t name_len = (uint8_t)strlen(entry->name);
		if (name_len > TELEM_NAME_MAX) name_len = TELEM_NAME_MAX;
		memcpy(&payload[pos], entry->name, name_len); pos += name_len;
		payload[pos++] = 0;

		uint8_t unit_len = (uint8_t)strlen(entry->unit);
		if (unit_len > TELEM_UNIT_MAX) unit_len = TELEM_UNIT_MAX;
		memcpy(&payload[pos], entry->unit, unit_len); pos += unit_len;
		payload[pos++] = 0;

		if (pos > 255 || !min_queue(MIN_ID_TELEMETRY, payload, pos, 0)) break;
		telemetry_meta_index++;
		sent++;
	}
	if (telemetry_meta_pending && telemetry_meta_index >= telemetry_count) {
		uint8_t end[3] = {TELEM_RSP_META_END, telemetry_count, telemetry_frame_count};
		if (min_queue(MIN_ID_TELEMETRY, end, sizeof(end), 0)) {
			telemetry_meta_pending = 0;
			if (telemetry_restart_after_metadata) {
				telemetry_restart_after_metadata = 0;
				telemetry_stream_enabled = 1;
				telemetry_next_stream_ms = 0;
			}
		}
	}
}

static void telemetry_send_values(void) {
	uint8_t payload[2 + TELEM_FRAME_MAX_DATA];
	for (uint8_t frame = 0; frame < telemetry_frame_count; frame++) {
		memset(payload, 0, 2 + telemetry_frame_lengths[frame]);
		payload[0] = TELEM_RSP_VALUES;
		payload[1] = frame;
		for (min_telemetry_entry_t *entry = telemetry_head; entry != NULL; entry = entry->next) {
			if (entry->frame_id == frame && entry->offset + entry->size <= telemetry_frame_lengths[frame]) {
				telemetry_copy_value(entry, &payload[2 + entry->offset]);
			}
		}
		uint8_t payload_len = 2 + telemetry_frame_lengths[frame];
		if (!min_queue(MIN_ID_TELEMETRY, payload, payload_len, 0)) {
			break;
		}
	}
}

void min_telemetry_process_command(uint8_t *payload, uint8_t len) {
	if (len < 1) return;
	if (payload[0] == TELEM_CMD_METADATA) {
		telemetry_meta_pending = 1;
		telemetry_meta_index = 0;
	} else if (payload[0] == TELEM_CMD_STREAM && len >= 2) {
		telemetry_stream_enabled = payload[1] ? 1 : 0;
		telemetry_next_stream_ms = 0;
	}
}

void min_telemetry_service(void) {
	if (telemetry_pending_unregister != NULL) {
		min_telemetry_entry_t *entry = telemetry_pending_unregister;
		telemetry_pending_unregister = NULL;
		uint8_t was_streaming = telemetry_stream_enabled;
		telemetry_stream_enabled = 0;
		telemetry_next_stream_ms = 0;
		if (telemetry_remove(entry)) {
			telemetry_relayout();
			telemetry_meta_index = 0;
			telemetry_meta_pending = 1;
			telemetry_restart_after_metadata = was_streaming;
		} else {
			telemetry_stream_enabled = was_streaming;
		}
	}
	if (telemetry_meta_pending) {
		telemetry_send_metadata();
	}
	if (telemetry_stream_enabled) {
		uint32_t now = min_time_ms();
		if (telemetry_next_stream_ms == 0 || (int32_t)(now - telemetry_next_stream_ms) >= 0) {
			telemetry_send_values();
			telemetry_next_stream_ms = now + TELEM_STREAM_INTERVAL_MS;
		}
	}
}

void min_telemetry_session_reset(void) {
	telemetry_stream_enabled = 0;
	telemetry_meta_pending = 0;
	telemetry_meta_index = 0;
	telemetry_next_stream_ms = 0;
	telemetry_restart_after_metadata = 0;
	telemetry_pending_unregister = NULL;
}

uint8_t min_telemetry_stream_enabled(void) {
	return telemetry_stream_enabled;
}
