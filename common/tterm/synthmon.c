/*
 * TTerm
 *
 * Copyright (c) 2020 Thorben Zethoff, Jens Kerrinnes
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

#include "synthmon.h"
#include <stdio.h>
#include "string.h"
#include "system.h"
#include "SignalGenerator.h"
#include "cli_common.h"
#include "VMSWrapper.h"
#include "SidProcessor.h"
#include "SidFilter.h"
#include "MidiProcessor.h"
#include "NoteMapper.h"
#include "DutyCompressor.h"
#include "tasks/tsk_sid.h"
#include "tasks/tsk_min.h"
#include "min_id.h"
#include "tasks/tsk_overlay.h"
#include "helper/teslaterm.h"
#include "helper/nvm.h"

#define APP_NAME        "synthmon"
#define APP_DESCRIPTION "Synthesizer status monitor"
#define APP_STACK       350

#define BAR_WIDTH  14
#define COL_W      66
#define EL         TERM_getVT100Code(_VT100_ERASE_LINE_END, 0)

uint8_t CMD_synthmon_main(TERMINAL_HANDLE *handle, uint8_t argCount, char **args);
void TASK_synthmon(void *pvParameters);
uint8_t INPUT_synthmon(TERMINAL_HANDLE *handle, uint16_t c);

uint8_t CMD_nvmmon_main(TERMINAL_HANDLE *handle, uint8_t argCount, char **args);

void con_info(TERMINAL_HANDLE *handle);
void con_numcon(TERMINAL_HANDLE *handle);
uint8_t CMD_con_app(TERMINAL_HANDLE *handle, uint8_t argCount, char **args);
void TASK_nvmmon(void *pvParameters);
uint8_t INPUT_nvmmon(TERMINAL_HANDLE *handle, uint16_t c);

uint8_t REGISTER_synthmon(TermCommandDescriptor *desc) {
	TERM_addCommand(CMD_synthmon_main, APP_NAME, APP_DESCRIPTION, 0, desc);
	TERM_addCommand(CMD_nvmmon_main, "nvmmon", "Interactive NVM map browser", 0, desc);
	return pdTRUE;
}

uint8_t CMD_synthmon_main(TERMINAL_HANDLE *handle, uint8_t argCount, char **args) {
	uint8_t currArg = 0;
	uint8_t returnCode = TERM_CMD_EXIT_SUCCESS;
	char **cpy_args = NULL;
	argCount++;
	if (argCount) {
		cpy_args = pvPortMalloc(sizeof(char *) * argCount);
		cpy_args[0] = pvPortMalloc(sizeof(APP_NAME));
		cpy_args[0] = memcpy(cpy_args[0], APP_NAME, sizeof(APP_NAME));
		for (; currArg < argCount - 1; currArg++) {
			uint16_t len = strlen(args[currArg]) + 1;
			cpy_args[currArg + 1] = pvPortMalloc(len);
			memcpy(cpy_args[currArg + 1], args[currArg], len);
		}
	}
	TermProgram *prog = pvPortMalloc(sizeof(TermProgram));
	prog->inputHandler = INPUT_synthmon;
	prog->args = cpy_args;
	prog->argCount = argCount;
	prog->userData = NULL;
	TERM_sendVT100Code(handle, _VT100_RESET, 0);
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);
	returnCode = xTaskCreate(TASK_synthmon, APP_NAME, APP_STACK, handle, tskIDLE_PRIORITY + 1, &prog->task) ? TERM_CMD_EXIT_PROC_STARTED : TERM_CMD_EXIT_ERROR;
	if (returnCode == TERM_CMD_EXIT_PROC_STARTED) TERM_attachProgramm(handle, prog);
	return returnCode;
}

/* ── helpers ──────────────────────────────────────────────────────────────── */

static void print_bar(TERMINAL_HANDLE *handle, uint32_t value, uint32_t max, uint8_t color) {
	uint8_t filled = (max > 0) ? (uint8_t)((value * BAR_WIDTH) / max) : 0;
	if (filled > BAR_WIDTH) filled = BAR_WIDTH;
	char buf[BAR_WIDTH + 3];
	buf[0] = '[';
	for (uint8_t i = 0; i < BAR_WIDTH; i++) buf[1 + i] = (i < filled) ? '#' : '.';
	buf[BAR_WIDTH + 1] = ']';
	buf[BAR_WIDTH + 2] = '\0';
	ttprintf("%s%s%s%s",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, color),
		buf,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE));
}

static void print_hline(TERMINAL_HANDLE *handle) {
	char line[COL_W + 1];
	line[0] = '+';
	for (uint8_t i = 1; i < COL_W - 1; i++) line[i] = '-';
	line[COL_W - 1] = '+';
	line[COL_W] = '\0';
	ttprintf("%s%s%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		line,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		EL);
}

static void print_section_header(TERMINAL_HANDLE *handle, const char *title) {
	uint8_t tlen = strlen(title);
	char trail[COL_W + 1];
	uint8_t trail_len = COL_W - 6 - tlen;
	for (uint8_t i = 0; i < trail_len; i++) trail[i] = '-';
	trail[trail_len] = '\0';
	ttprintf("%s+-- %s%s%s %s%s+%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_BRIGHT, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
		title,
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		trail,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		EL);
}

/* ── MIDI display ─────────────────────────────────────────────────────────── */

static const char *note_name(uint8_t note) {
	static const char *names[] = {"C ","C#","D ","D#","E ","F ","F#","G ","G#","A ","A#","B "};
	return names[note % 12];
}

static void print_midi(TERMINAL_HANDLE *handle) {
	print_section_header(handle, "MIDI Voices");

	ttprintf("%s| %sV# Note  Ch Freq bar         PW bar           Vol bar%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		EL);
	print_hline(handle);

	for (uint8_t i = 0; i < SIGGEN_VOICECOUNT; i++) {
		VMS_VoiceData_t *v = &(VMSW_getVoiceData()[i]);
		uint8_t active = v->on;
		uint8_t row_color = active ? _VT100_GREEN : _VT100_WHITE;

		ttprintf("%s| %s%d %s%s%s  %2d ",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, row_color),
			i,
			note_name(v->sourceNote),
			active ? "*" : " ",
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			v->sourceChannel);
		print_bar(handle, v->freqCurrent, 200000, active ? _VT100_CYAN : _VT100_BLUE);
		ttprintf(" ");
		print_bar(handle, v->onTimeCurrent, 500, active ? _VT100_MAGENTA : _VT100_BLUE);
		ttprintf(" ");
		print_bar(handle, v->volumeCurrent, 0xffff, active ? _VT100_GREEN : _VT100_BLUE);
		if (v->hypervoiceCount > 0) {
			ttprintf(" H%u%s\r\n", v->hypervoiceCount, EL);
		} else {
			ttprintf("%s\r\n", EL);
		}
	}

	print_section_header(handle, "Channel Maps");
	for (uint8_t i = 0; i < MIDI_CHANNELCOUNT; i += 2) {
		const char *n0 = Mapper_getProgrammName(i);
		const char *n1 = (i + 1 < MIDI_CHANNELCOUNT) ? Mapper_getProgrammName(i + 1) : NULL;
			ttprintf("%s|%s %s[%2d]%s %-22s  %s[%2d]%s %-22s%s|%s%s\r\n",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW), i,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			n0 ? n0 : "-",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW), i + 1,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			n1 ? n1 : "-",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			EL);
	}
	print_hline(handle);
}

/* ── SID display ──────────────────────────────────────────────────────────── */

static const char *adsr_state_name(uint8_t s) {
	switch (s) {
		case 0: return "ATK";
		case 1: return "DCY";
		case 2: return "SUS";
		case 3: return "REL";
		default: return "---";
	}
}

static void print_sid(TERMINAL_HANDLE *handle) {
	print_section_header(handle, "SID Channels");

	ttprintf("%s| %s Ch  Wave     ADSR  Freq(dHz)            Vol%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		EL);
	print_hline(handle);

	for (uint8_t i = 0; i < N_SIDCHANNEL; i++) {
		SIDChannelData_t *ch = &(SID_getChannelData()[i]);
		uint8_t active = (ch->currentEnvelopeVolume > 0);
		uint8_t row_color = active ? _VT100_GREEN : _VT100_WHITE;

		ttprintf("%s|%s  %s%d   %-8s [%s] ",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, row_color),
			active ? "*" : " ",
			i,
			SID_getWaveName(ch),
			adsr_state_name(ch->adsrState));
		ttprintf("%s", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		print_bar(handle, ch->frequency_dHz, 200000, active ? _VT100_CYAN : _VT100_BLUE);
		ttprintf(" %6u dHz%s\r\n", ch->frequency_dHz, EL);

		ttprintf("%s|%s                     Vol: ",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		print_bar(handle, ch->currentEnvelopeVolume, 0xffff, active ? _VT100_GREEN : _VT100_BLUE);
		ttprintf(" %04x  mVol:%d%s\r\n", ch->currentEnvelopeVolume, SID_filterData.channelVolume[i], EL);

		print_hline(handle);
	}
}

/* ── compressor display ───────────────────────────────────────────────────── */

static void print_compressor(TERMINAL_HANDLE *handle) {
	print_section_header(handle, "Duty Compressor");

	uint32_t gain = Comp_getGain();
	uint32_t state = Comp_getState();
	uint32_t maxDuty = Comp_getMaxDutyOffset();

	static const char *state_names[] = {"ATTACK ", "SUSTAIN", "RELEASE"};
	const char *sname = (state < 3) ? state_names[state] : "???    ";

	uint8_t gain_color = (gain > (COMP_UNITYGAIN * 3 / 4)) ? _VT100_GREEN :
	                     (gain > (COMP_UNITYGAIN / 2))      ? _VT100_YELLOW : _VT100_RED;

	ttprintf("%s|%s %sState:%s %s  Gain: ",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		sname);
	print_bar(handle, gain, COMP_UNITYGAIN, gain_color);
	ttprintf(" %5u  maxDuty:%u%s\r\n", gain, maxDuty, EL);
	print_hline(handle);
}

/* ── title banner ─────────────────────────────────────────────────────────── */

static void print_banner(TERMINAL_HANDLE *handle, uint8_t synth) {
	static const char *logo[] = {
		" _   _  ____   _____",
		"| | | ||  _ \\  |___ /",
		"| | | || | | |  |_ \\",
		"| |_| || |_| | ___) |",
		" \\___/ |____/ |____/ ",
	};

	static const char *mode_str[] = {"OFF", "MIDI", "SID", "TR", "MIDI+QCW", "SID+QCW"};
	const char *mstr = (synth < 6) ? mode_str[synth] : "?";
	uint8_t mcolor = (synth == SYNTH_OFF)                              ? _VT100_RED :
	                 (synth == SYNTH_SID || synth == SYNTH_SID_QCW)    ? _VT100_MAGENTA
	                                                                    : _VT100_CYAN;

	static const char *sidebar[] = {
		"  synthmon",
		"  UD3 Synthesizer Monitor",
		"",
		"  [q] quit",
	};

	for (uint8_t r = 0; r < 5; r++) {
		ttprintf("%s%s%s",
			TERM_getVT100Code(_VT100_BRIGHT, 0),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			logo[r]);
		ttprintf("%s", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		if (r < 4) {
			if (r == 2) {
				ttprintf("  Mode: %s%s%s%s",
					TERM_getVT100Code(_VT100_BRIGHT, 0),
					TERM_getVT100Code(_VT100_FOREGROUND_COLOR, mcolor),
					mstr,
					TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
			} else {
				ttprintf("%s%s%s",
					TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
					sidebar[r],
					TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
			}
		}
		ttprintf("%s\r\n", EL);
	}
	if (!synth) {
		print_hline(handle);
	}
}

/* ── main task ────────────────────────────────────────────────────────────── */

void TASK_synthmon(void *pvParameters) {
	TERMINAL_HANDLE *handle = (TERMINAL_HANDLE *)pvParameters;
	char c = 0;

	TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);

	do {
		TERM_setCursorPos(handle, 1, 1);

		uint8_t synth = param.synth;

		print_banner(handle, synth);

		if (synth == SYNTH_SID || synth == SYNTH_SID_QCW) {
			print_sid(handle);
			print_compressor(handle);
		} else if (synth == SYNTH_MIDI || synth == SYNTH_MIDI_QCW) {
			print_midi(handle);
			print_compressor(handle);
		} else {
			ttprintf("  %sNo synthesizer active%s%s\r\n",
				TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_RED),
				TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
				EL);
			print_hline(handle);
		}

		ttprintf("\x1b[J");

		xStreamBufferReceive(handle->currProgram->inputStream, &c, sizeof(c), pdMS_TO_TICKS(500));
	} while (c != CTRL_C);

	TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);
	TERM_killProgramm(handle);
}

/* ── input handler ────────────────────────────────────────────────────────── */

uint8_t INPUT_synthmon(TERMINAL_HANDLE *handle, uint16_t c) {
	if (handle->currProgram->inputStream == NULL) return TERM_CMD_EXIT_SUCCESS;
	switch (c) {
		case 'q':
		case CTRL_C:
			c = CTRL_C;
			xStreamBufferSend(handle->currProgram->inputStream, &c, 1, 20);
			return TERM_CMD_EXIT_SUCCESS;
		default:
			return TERM_CMD_CONTINUE;
	}
}

/* ── NVM map browser ──────────────────────────────────────────────────────── */

#define NVMMON_MAX_MAPS   64
#define NVMMON_MODE_LIST   0
#define NVMMON_MODE_DETAIL 1
#define NVMMON_MODE_BLOCK  2

#define NVMMON_CHAIN_DEPTH 32

static const char *vms_type_name(VMS_MODTYPE t) {
	switch (t) {
		case VMS_EXP:     return "EXP    ";
		case VMS_EXP_INV: return "EXP_INV";
		case VMS_LIN:     return "LIN    ";
		case VMS_SIN:     return "SIN    ";
		case VMS_JUMP:    return "JUMP   ";
		case VMS_DELAY:   return "DELAY  ";
		default:          return "?      ";
	}
}

static const char *vms_target_name(KNOWN_VALUE t) {
	switch (t) {
		case onTime:        return "onTime";
		case maxOnTime:     return "maxOnTime";
		case minOnTime:     return "minOnTime";
		case otCurrent:     return "otCurrent";
		case otTarget:      return "otTarget";
		case otFactor:      return "otFactor";
		case frequency:     return "frequency";
		case freqCurrent:   return "freqCurrent";
		case freqTarget:    return "freqTarget";
		case freqFactor:    return "freqFactor";
		case noise:         return "noise";
		case pTime:         return "pTime";
		case circ1:         return "circ1";
		case circ2:         return "circ2";
		case circ3:         return "circ3";
		case circ4:         return "circ4";
		case HyperVoice_Count:  return "HV_Count";
		case HyperVoice_Phase:  return "HV_Phase";
		case HyperVoice_Volume: return "HV_Volume";
		case volume:        return "volume";
		case volumeTarget:  return "volumeTarget";
		case volumeCurrent: return "volumeCurrent";
		case volumeFactor:  return "volumeFactor";
		case portamento:      return "portamento";
		case portamentoSpeed: return "portamentoSpeed";
		case CC_5:            return "CC_5";
		case burstLength:     return "burstLength";
		default:
			if (t >= CC_102 && t <= CC_119) return "CC_10x";
			return "?";
	}
}

typedef struct {
	uint8_t  mode;
	int16_t  selected;
	int16_t  map_count;
	int16_t  entry_selected;
	uint16_t block_chain[NVMMON_CHAIN_DEPTH];
	uint8_t  chain_depth;
	MAPTABLE_HEADER_t *maps[NVMMON_MAX_MAPS];
} nvmmon_state_t;

static void nvm_build_index(nvmmon_state_t *state) {
	state->map_count = 0;
	MAPTABLE_HEADER_t *map = (MAPTABLE_HEADER_t *)NVM_mapMem;
	const uint8_t *map_end = (const uint8_t *)NVM_mapMem + MAPMEM_SIZE;
	while (state->map_count < NVMMON_MAX_MAPS) {
		if ((const uint8_t *)map >= map_end) break;
		if (!map->listEntries) break;
		state->maps[state->map_count++] = map;
		MAPTABLE_ENTRY_t *ptr = MAPPER_ENTRY_FROM_HEADER(map, 0);
		ptr += map->listEntries;
		map = (MAPTABLE_HEADER_t *)ptr;
	}
}

static void print_nvmmon_list(TERMINAL_HANDLE *handle, nvmmon_state_t *state) {
	print_section_header(handle, "NVM Map Browser");
	ttprintf("%s| %s #   Prog range  Entries  Name%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	print_hline(handle);

	if (state->map_count == 0) {
		ttprintf("%s|%s  (no maps in NVM)%s%s\r\n",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_RED),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	} else {
		for (int16_t i = 0; i < state->map_count; i++) {
			MAPTABLE_HEADER_t *m = state->maps[i];
			uint8_t sel = (i == state->selected);
			ttprintf("%s|%s%s%s %2d  %3d - %3d   %3d      %-18s%s%s\r\n",
				TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
				sel ? TERM_getVT100Code(_VT100_BRIGHT, 0) : "",
				sel ? TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN) :
				      TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
				sel ? "> " : "  ",
				i,
				m->programNumberStart, m->programNumberEnd,
				m->listEntries,
				m->name,
				TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
		}
	}

	print_hline(handle);
	ttprintf("%s|%s [UP/DOWN] navigate  [Enter/->] view entries  [q] quit%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	print_hline(handle);
}

static void print_nvmmon_detail(TERMINAL_HANDLE *handle, nvmmon_state_t *state) {
	MAPTABLE_HEADER_t *m = state->maps[state->selected];

	print_section_header(handle, m->name);
	ttprintf("%s|%s Program: %u - %u   Entries: %u%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
		m->programNumberStart, m->programNumberEnd, m->listEntries,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	print_hline(handle);

	ttprintf("%s| %s Note range  FreqOff    OT  Flags  BlockID%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	print_hline(handle);

	for (int16_t i = 0; i < (int16_t)m->listEntries; i++) {
		MAPTABLE_ENTRY_t *e = MAPPER_ENTRY_FROM_HEADER(m, i);
		uint8_t sel = (i == state->entry_selected);
		ttprintf("%s|%s%s%s%s%3d - %3d%s  %6d   %3u   0x%02x   0x%04x%s%s\r\n",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			sel ? TERM_getVT100Code(_VT100_BRIGHT, 0) : "",
			sel ? TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN) :
			      TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			sel ? "> " : "  ",
			note_name(e->startNote), e->startNote,
			e->endNote,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			e->data.noteFreq,
			e->data.targetOT,
			e->data.flags,
			e->data.startblockID,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	}

	print_hline(handle);
	ttprintf("%s|%s [UP/DOWN] navigate  [Enter/->] view block chain  [<-/b] back  [q] quit%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	print_hline(handle);
}

static void print_nvmmon_block(TERMINAL_HANDLE *handle, nvmmon_state_t *state) {
	uint32_t blk_cnt = nvm_get_blk_cnt(NVM_blocks);
	uint16_t id = state->block_chain[state->chain_depth];

	char title[32];
	snprintf(title, sizeof(title), "Block %u", id);
	print_section_header(handle, title);

	if (id == VMS_BLOCKID_INVALID || id == 0 || id > blk_cnt) {
		ttprintf("%s|%s  (invalid block ID 0x%04x)%s%s\r\n",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_RED),
			id,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
		print_hline(handle);
		ttprintf("%s|%s [<-/b] back  [q] quit%s%s\r\n",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
		print_hline(handle);
		return;
	}

	const VMS_Block_t *blk = &NVM_blocks[id];

	ttprintf("%s| %sType%s     %-9s %sTarget%s %-14s %sPeriod%s %u ms%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		vms_type_name(blk->type),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		vms_target_name(blk->target),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		blk->periodMs,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);

	ttprintf("%s|%s  targetFactor: %-10d  param1: %-10d  param2: %-10d  param3: %-10d%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		blk->targetFactor, blk->param1, blk->param2, blk->param3,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);

	ttprintf("%s|%s  behavior: %-8s  flags: 0x%08x%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		(blk->behavior == NORMAL) ? "NORMAL" : "INVERTED",
		blk->flags,
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);

	print_hline(handle);

	ttprintf("%s| %s offBlock%s   ",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	if (blk->offBlock == VMS_BLOCKID_INVALID) {
		ttprintf("%s----%s",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	} else {
		ttprintf("%s#%-4u%s",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
			blk->offBlock,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	}
	ttprintf("%s%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);

	ttprintf("%s| %snextBlocks%s  ",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	for (uint8_t i = 0; i < VMS_MAX_BRANCHES; i++) {
		if (blk->nextBlocks[i] == VMS_BLOCKID_INVALID) {
			ttprintf("[%s----%s] ",
				TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
				TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		} else {
			ttprintf("[%s#%-3u%s] ",
				TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN),
				blk->nextBlocks[i],
				TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		}
	}
	ttprintf("%s%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);

	print_section_header(handle, "Block Chain");
	ttprintf("%s| %s",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	const VMS_Block_t *cur = blk;
	uint16_t cur_id = id;
	uint8_t steps = 0;
	uint8_t visited[64];
	memset(visited, 0, sizeof(visited));
	while (cur_id != VMS_BLOCKID_INVALID && cur_id != 0 && cur_id <= blk_cnt && steps < 20) {
		if (cur_id < 64) {
			if (visited[cur_id]) {
				ttprintf("%s#%u (loop)%s",
					TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_RED),
					cur_id,
					TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
				break;
			}
			visited[cur_id] = 1;
		}
		ttprintf("%s#%u%s[%s%s%s]%s",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN),
			cur_id,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
			vms_type_name(cur->type),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		uint16_t next = cur->nextBlocks[0];
		if (next == VMS_BLOCKID_INVALID || next == 0 || next > blk_cnt) {
			ttprintf(" %s-->%s end",
				TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
				TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
			break;
		}
		ttprintf(" %s-->%s ",
			TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		cur_id = next;
		cur = &NVM_blocks[cur_id];
		steps++;
	}
	ttprintf("%s%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);

	print_hline(handle);
	ttprintf("%s|%s [<-/b] back  ",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE));
	for (uint8_t i = 0; i < VMS_MAX_BRANCHES; i++) {
		if (blk->nextBlocks[i] != VMS_BLOCKID_INVALID) {
			ttprintf("%s[%u] next[%u]  %s",
				TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN),
				i + 1,
				blk->nextBlocks[i],
				TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		}
	}
	ttprintf("%s[q] quit%s%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	print_hline(handle);
}

void TASK_nvmmon(void *pvParameters) {
	TERMINAL_HANDLE *handle = (TERMINAL_HANDLE *)pvParameters;
	char c = 0;

	nvmmon_state_t *state = (nvmmon_state_t *)handle->currProgram->userData;
	nvm_build_index(state);

	TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);

	do {
		TERM_setCursorPos(handle, 1, 1);

		if (state->mode == NVMMON_MODE_LIST) {
			print_nvmmon_list(handle, state);
		} else if (state->mode == NVMMON_MODE_DETAIL) {
			print_nvmmon_detail(handle, state);
		} else {
			print_nvmmon_block(handle, state);
		}

		ttprintf("\x1b[J");

		xStreamBufferReceive(handle->currProgram->inputStream, &c, sizeof(c), pdMS_TO_TICKS(200));
	} while (c != CTRL_C);

	TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);
	vPortFree(state);
	TERM_killProgramm(handle);
}

uint8_t INPUT_nvmmon(TERMINAL_HANDLE *handle, uint16_t c) {
	if (handle->currProgram->inputStream == NULL) return TERM_CMD_EXIT_SUCCESS;
	nvmmon_state_t *state = (nvmmon_state_t *)handle->currProgram->userData;
	switch (c) {
		case 'q':
		case CTRL_C:
			c = CTRL_C;
			xStreamBufferSend(handle->currProgram->inputStream, &c, 1, 20);
			return TERM_CMD_EXIT_SUCCESS;
		case _VT100_CURSOR_UP:
			if (state->mode == NVMMON_MODE_LIST && state->selected > 0)
				state->selected--;
			else if (state->mode == NVMMON_MODE_DETAIL && state->entry_selected > 0)
				state->entry_selected--;
			return TERM_CMD_CONTINUE;
		case _VT100_CURSOR_DOWN:
			if (state->mode == NVMMON_MODE_LIST && state->selected < state->map_count - 1)
				state->selected++;
			else if (state->mode == NVMMON_MODE_DETAIL) {
				MAPTABLE_HEADER_t *m = state->maps[state->selected];
				if (state->entry_selected < (int16_t)m->listEntries - 1)
					state->entry_selected++;
			}
			return TERM_CMD_CONTINUE;
		case '\r':
		case _VT100_CURSOR_FORWARD:
			if (state->mode == NVMMON_MODE_LIST && state->map_count > 0) {
				state->entry_selected = 0;
				state->mode = NVMMON_MODE_DETAIL;
			} else if (state->mode == NVMMON_MODE_DETAIL) {
				MAPTABLE_HEADER_t *m = state->maps[state->selected];
				MAPTABLE_ENTRY_t *e = MAPPER_ENTRY_FROM_HEADER(m, state->entry_selected);
				if (e->data.startblockID != VMS_BLOCKID_INVALID) {
					state->chain_depth = 0;
					state->block_chain[0] = e->data.startblockID;
					state->mode = NVMMON_MODE_BLOCK;
				}
			} else if (state->mode == NVMMON_MODE_BLOCK) {
				uint16_t cur_id = state->block_chain[state->chain_depth];
				uint32_t blk_cnt = nvm_get_blk_cnt(NVM_blocks);
				if (cur_id != VMS_BLOCKID_INVALID && cur_id != 0 && cur_id <= blk_cnt) {
					const VMS_Block_t *blk = &NVM_blocks[cur_id];
					uint16_t next = blk->nextBlocks[0];
					if (next != VMS_BLOCKID_INVALID && next != 0 && next <= blk_cnt
					    && state->chain_depth + 1 < NVMMON_CHAIN_DEPTH) {
						state->chain_depth++;
						state->block_chain[state->chain_depth] = next;
					}
				}
			}
			return TERM_CMD_CONTINUE;
		case '1': case '2': case '3': case '4':
			if (state->mode == NVMMON_MODE_BLOCK) {
				uint8_t branch = (uint8_t)(c - '1');
				uint16_t cur_id = state->block_chain[state->chain_depth];
				uint32_t blk_cnt = nvm_get_blk_cnt(NVM_blocks);
				if (cur_id != VMS_BLOCKID_INVALID && cur_id != 0 && cur_id <= blk_cnt) {
					const VMS_Block_t *blk = &NVM_blocks[cur_id];
					uint16_t next = blk->nextBlocks[branch];
					if (next != VMS_BLOCKID_INVALID && next != 0 && next <= blk_cnt
					    && state->chain_depth + 1 < NVMMON_CHAIN_DEPTH) {
						state->chain_depth++;
						state->block_chain[state->chain_depth] = next;
					}
				}
			}
			return TERM_CMD_CONTINUE;
		case 'b':
		case _VT100_CURSOR_BACK:
			if (state->mode == NVMMON_MODE_BLOCK) {
				if (state->chain_depth > 0)
					state->chain_depth--;
				else
					state->mode = NVMMON_MODE_DETAIL;
			} else {
				state->mode = NVMMON_MODE_LIST;
			}
			return TERM_CMD_CONTINUE;
		default:
			return TERM_CMD_CONTINUE;
	}
}

uint8_t CMD_nvmmon_main(TERMINAL_HANDLE *handle, uint8_t argCount, char **args) {
	nvmmon_state_t *state = pvPortMalloc(sizeof(nvmmon_state_t));
	if (!state) return TERM_CMD_EXIT_ERROR;
	state->mode = NVMMON_MODE_LIST;
	state->selected = 0;
	state->map_count = 0;
	state->entry_selected = 0;
	state->chain_depth = 0;
	memset(state->block_chain, 0xff, sizeof(state->block_chain));

	TermProgram *prog = pvPortMalloc(sizeof(TermProgram));
	if (!prog) {
		vPortFree(state);
		return TERM_CMD_EXIT_ERROR;
	}
	prog->inputHandler = INPUT_nvmmon;
	prog->args = NULL;
	prog->argCount = 0;
	prog->userData = state;
	TERM_sendVT100Code(handle, _VT100_RESET, 0);
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);
	uint8_t returnCode = xTaskCreate(TASK_nvmmon, "nvmmon", APP_STACK, handle, tskIDLE_PRIORITY + 1, &prog->task)
		? TERM_CMD_EXIT_PROC_STARTED : TERM_CMD_EXIT_ERROR;
	if (returnCode == TERM_CMD_EXIT_PROC_STARTED) {
		TERM_attachProgramm(handle, prog);
	} else {
		vPortFree(state);
		vPortFree(prog);
	}
	return returnCode;
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* Interactive telemetry layout editor                                        */
/* ─────────────────────────────────────────────────────────────────────────── */

#define TELE_TOTAL_SLOTS   (N_GAUGES + N_CHARTS)
#define TELE_PICKER_VISIBLE 10
#define TELE_LIVE_VISIBLE 14

typedef enum {
	TELE_VIEW_LAYOUT = 0,
	TELE_VIEW_PICKER,
	TELE_VIEW_LIVE
} tele_view_t;

typedef struct {
	uint8_t  view;
	uint8_t  slot;
	int16_t  picker_index;
	int16_t  picker_top;
	int16_t  live_index;
	int16_t  live_top;
	char     status[48];
} telemetry_app_state_t;

static uint8_t tele_slot_is_chart(uint8_t slot) {
	return slot >= N_GAUGES;
}

static uint8_t tele_slot_number(uint8_t slot) {
	return tele_slot_is_chart(slot) ? (slot - N_GAUGES) : slot;
}

static const char *tele_slot_kind(uint8_t slot) {
	return tele_slot_is_chart(slot) ? "Chart" : "Gauge";
}

static int8_t tele_slot_assignment(uint8_t slot) {
	uint8_t chart = tele_slot_is_chart(slot);
	uint8_t target = tele_slot_number(slot);
	for(uint8_t i = 0; i < N_TELE; i++){
		int8_t assigned = chart ? tt.a[i].chart : tt.a[i].gauge;
		if(assigned == (int8_t)target) return (int8_t)i;
	}
	return -1;
}

static void tele_slot_clear(uint8_t slot) {
	uint8_t chart = tele_slot_is_chart(slot);
	uint8_t target = tele_slot_number(slot);
	for(uint8_t i = 0; i < N_TELE; i++){
		if(chart){
			if(tt.a[i].chart == (int8_t)target) tt.a[i].chart = TT_NO_TELEMETRY;
		}else{
			if(tt.a[i].gauge == (int8_t)target) tt.a[i].gauge = TT_NO_TELEMETRY;
		}
	}
}

static void tele_send_slot_config(TERMINAL_HANDLE *handle, uint8_t slot, int16_t item);

static void tele_slot_assign(TERMINAL_HANDLE *handle, uint8_t slot, int16_t item) {
	uint8_t chart = tele_slot_is_chart(slot);
	uint8_t target = tele_slot_number(slot);
	tele_slot_clear(slot);
	if(item >= 0 && item < (int16_t)N_TELE){
		if(chart) tt.a[item].chart = (int8_t)target;
		else      tt.a[item].gauge = (int8_t)target;
	}
	tele_send_slot_config(handle, slot, item);
	telemetry_layout_capture();
}

static void tele_print_value(TERMINAL_HANDLE *handle, const TELE *item) {
	if(item->divider > 1){
		ttprintf("%.2f", (float)item->value / (float)item->divider);
	}else{
		ttprintf("%i", item->value);
	}
	if(item->unit != TT_UNIT_NONE){
		ttprintf(" %s", units[item->unit]);
	}
}

static void tele_send_slot_config(TERMINAL_HANDLE *handle, uint8_t slot, int16_t item) {
	uint8_t chart = tele_slot_is_chart(slot);
	uint8_t target = tele_slot_number(slot);
	if(item >= 0 && item < (int16_t)N_TELE){
		TELE *source = &tt.a[item];
		if(chart){
			if(source->high_res){
				send_chart_config32(target, source->min, source->max, source->offset,
					source->divider, source->unit, source->name, handle);
			}else{
				send_chart_config(target, source->min, source->max, source->offset,
					source->unit, source->name, handle);
			}
		}else{
			if(source->high_res){
				send_gauge_config32(target, source->min, source->max,
					source->divider, source->name, handle);
			}else{
				send_gauge_config(target, source->min, source->max,
					source->name, handle);
			}
		}
	}else{
		if(chart){
			send_chart_config(target, 0, 0, 0, TT_UNIT_NONE, "none", handle);
		}else{
			send_gauge_config(target, 0, 0, "none", handle);
		}
	}
}

static void tele_switch_view(TERMINAL_HANDLE *handle, telemetry_app_state_t *state, tele_view_t view) {
	if(state->view != view){
		TERM_sendVT100Code(handle, _VT100_CLS, 0);
	}
	state->view = view;
}

static void tele_print_layout(TERMINAL_HANDLE *handle, telemetry_app_state_t *state) {
	ttprintf("+-- TELEMETRY LAYOUT ------------------------------------------------------+\r\n");
	ttprintf("| %s[UP/DOWN]%s select  %s[Enter]%s assign  %s[n]%s clear  %s[v]%s live  %s[q]%s quit\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	ttprintf("+--------------------------------------------------------------------------+\r\n");

	ttprintf("| %sGAUGES%s                                                                  |\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	for(uint8_t g = 0; g < N_GAUGES; g++){
		int8_t item = tele_slot_assignment(g);
		uint8_t selected = (state->slot == g);
		ttprintf("| %s%c Gauge %u:%s ",
			selected ? TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN) :
			           TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			selected ? '>' : ' ', g,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		if(item >= 0){
			ttprintf("%-14.14s ", tt.a[item].name);
			tele_print_value(handle, &tt.a[item]);
		}else{
			ttprintf("%-14s", "(none)");
		}
		ttprintf("%s\r\n", EL);
	}

	ttprintf("| %sCHARTS%s                                                                  |\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	for(uint8_t c = 0; c < N_CHARTS; c++){
		uint8_t slot = N_GAUGES + c;
		int8_t item = tele_slot_assignment(slot);
		uint8_t selected = (state->slot == slot);
		ttprintf("| %s%c Chart %u:%s ",
			selected ? TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN) :
			           TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			selected ? '>' : ' ', c,
			TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
		if(item >= 0){
			ttprintf("%-14.14s ", tt.a[item].name);
			tele_print_value(handle, &tt.a[item]);
		}else{
			ttprintf("%-14s", "(none)");
		}
		ttprintf("%s\r\n", EL);
	}

	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("| %s", state->status[0] ? state->status : "Use 'eeprom save' to persist the layout");
	ttprintf("%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void tele_print_live(TERMINAL_HANDLE *handle, telemetry_app_state_t *state) {
	int16_t top = state->live_top;
	if(state->live_index < top) top = state->live_index;
	if(state->live_index >= top + TELE_LIVE_VISIBLE) top = state->live_index - TELE_LIVE_VISIBLE + 1;
	if(top > (int16_t)N_TELE - TELE_LIVE_VISIBLE) top = (int16_t)N_TELE - TELE_LIVE_VISIBLE;
	if(top < 0) top = 0;
	state->live_top = top;

	ttprintf("+-- LIVE TELEMETRY --------------------------------------------------------+\r\n");
	ttprintf("| %s[UP/DOWN]%s scroll  %s[v]%s layout  %s[q]%s quit\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("| %s #  %-14s %-14s  Assign%s\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN),
		"Name", "Value",
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	for(int16_t i = top; i < top + TELE_LIVE_VISIBLE && i < (int16_t)N_TELE; i++){
		uint8_t selected = (state->live_index == i);
		ttprintf("| %s%c%2u ",
			selected ? TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN) :
			           TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			selected ? '>' : ' ', i + 1);
		ttprintf("%-14.14s ", tt.a[i].name);
		tele_print_value(handle, &tt.a[i]);
		ttprintf("  ");
		if(tt.a[i].gauge >= 0) ttprintf("G%i ", tt.a[i].gauge);
		if(tt.a[i].chart >= 0) ttprintf("C%i", tt.a[i].chart);
		ttprintf("%s%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	}
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void tele_print_picker(TERMINAL_HANDLE *handle, telemetry_app_state_t *state) {
	uint8_t slot = state->slot;
	int16_t total = (int16_t)N_TELE + 1;
	int16_t top = state->picker_top;

	if(state->picker_index < top) top = state->picker_index;
	if(state->picker_index >= top + TELE_PICKER_VISIBLE) top = state->picker_index - TELE_PICKER_VISIBLE + 1;
	if(top > total - TELE_PICKER_VISIBLE) top = total - TELE_PICKER_VISIBLE;
	if(top < 0) top = 0;
	state->picker_top = top;

	ttprintf("+-- ASSIGN %s %u --------------------------------------------------------+\r\n",
		tele_slot_kind(slot), tele_slot_number(slot));
	ttprintf("| %s[UP/DOWN]%s source  %s[Enter]%s assign  %s[n]%s none  %s[Esc]%s back  %s[q]%s quit\r\n",
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0),
		TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW),
		TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	ttprintf("+--------------------------------------------------------------------------+\r\n");

	for(int16_t row = top; row < top + TELE_PICKER_VISIBLE && row < total; row++){
		uint8_t selected = (row == state->picker_index);
		ttprintf("| %s%c ",
			selected ? TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN) :
			           TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_WHITE),
			selected ? '>' : ' ');
		if(row == 0){
			ttprintf("%s(none)%s", selected ? "" : "", "");
		}else{
			int8_t item = row - 1;
			int8_t current = tele_slot_assignment(slot);
			ttprintf("%c %-14.14s ", current == item ? '*' : ' ', tt.a[item].name);
			tele_print_value(handle, &tt.a[item]);
		}
		ttprintf("%s%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0), EL);
	}
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("| %s", state->status[0] ? state->status : "Layout changes are kept in RAM until 'eeprom save'");
	ttprintf("%s\r\n", TERM_getVT100Code(_VT100_RESET_ATTRIB, 0));
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void telemetry_app_draw(TERMINAL_HANDLE *handle, telemetry_app_state_t *state) {
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);
	if(state->view == TELE_VIEW_LAYOUT) tele_print_layout(handle, state);
	else if(state->view == TELE_VIEW_LIVE) tele_print_live(handle, state);
	else tele_print_picker(handle, state);
}

static void telemetry_app_open_picker(TERMINAL_HANDLE *handle, telemetry_app_state_t *state) {
	int8_t current = tele_slot_assignment(state->slot);
	tele_switch_view(handle, state, TELE_VIEW_PICKER);
	state->picker_index = (current >= 0) ? current + 1 : 0;
	state->picker_top = 0;
	state->status[0] = 0;
}

static void telemetry_app_clear_slot(TERMINAL_HANDLE *handle, telemetry_app_state_t *state) {
	tele_slot_clear(state->slot);
	tele_send_slot_config(handle, state->slot, -1);
	telemetry_layout_capture();
	snprintf(state->status, sizeof(state->status), "Cleared %s %u",
		tele_slot_kind(state->slot), tele_slot_number(state->slot));
}

static uint8_t INPUT_telemetry_app(TERMINAL_HANDLE *handle, uint16_t c) {
	if(handle->currProgram->inputStream == NULL) return TERM_CMD_EXIT_SUCCESS;
	telemetry_app_state_t *state = (telemetry_app_state_t *)handle->currProgram->userData;

	if(c == 'q' || c == CTRL_C){
		c = CTRL_C;
		xStreamBufferSend(handle->currProgram->inputStream, &c, 1, 20);
		return TERM_CMD_EXIT_SUCCESS;
	}

	if(state->view == TELE_VIEW_LAYOUT){
		switch(c){
			case _VT100_CURSOR_UP:
				if(state->slot > 0) state->slot--;
				state->status[0] = 0;
				return TERM_CMD_CONTINUE;
			case _VT100_CURSOR_DOWN:
				if(state->slot + 1 < TELE_TOTAL_SLOTS) state->slot++;
				state->status[0] = 0;
				return TERM_CMD_CONTINUE;
			case '\r':
				telemetry_app_open_picker(handle, state);
				return TERM_CMD_CONTINUE;
			case 'n':
			case 'd':
				telemetry_app_clear_slot(handle, state);
				return TERM_CMD_CONTINUE;
			case 'v':
			case '\t':
				state->live_index = 0;
				state->live_top = 0;
				tele_switch_view(handle, state, TELE_VIEW_LIVE);
				state->status[0] = 0;
				return TERM_CMD_CONTINUE;
			case 's':
				snprintf(state->status, sizeof(state->status), "Run 'eeprom save' to persist this layout");
				return TERM_CMD_CONTINUE;
			default:
				return TERM_CMD_CONTINUE;
		}
	}

	if(state->view == TELE_VIEW_PICKER){
		int16_t total = (int16_t)N_TELE + 1;
		switch(c){
			case _VT100_CURSOR_UP:
				if(state->picker_index > 0) state->picker_index--;
				return TERM_CMD_CONTINUE;
			case _VT100_CURSOR_DOWN:
				if(state->picker_index + 1 < total) state->picker_index++;
				return TERM_CMD_CONTINUE;
			case 'n':
				state->picker_index = 0;
				return TERM_CMD_CONTINUE;
			case '\r':
				tele_slot_assign(handle, state->slot, state->picker_index == 0 ? -1 : state->picker_index - 1);
				snprintf(state->status, sizeof(state->status), "Assigned %s %u",
					tele_slot_kind(state->slot), tele_slot_number(state->slot));
				tele_switch_view(handle, state, TELE_VIEW_LAYOUT);
				return TERM_CMD_CONTINUE;
			case 27:
			case _VT100_CURSOR_BACK:
				tele_switch_view(handle, state, TELE_VIEW_LAYOUT);
				return TERM_CMD_CONTINUE;
			default:
				return TERM_CMD_CONTINUE;
		}
	}

	if(state->view == TELE_VIEW_LIVE){
		switch(c){
			case _VT100_CURSOR_UP:
				if(state->live_index > 0) state->live_index--;
				return TERM_CMD_CONTINUE;
			case _VT100_CURSOR_DOWN:
				if(state->live_index + 1 < (int16_t)N_TELE) state->live_index++;
				return TERM_CMD_CONTINUE;
			case 'v':
			case '\t':
				tele_switch_view(handle, state, TELE_VIEW_LAYOUT);
				return TERM_CMD_CONTINUE;
			default:
				return TERM_CMD_CONTINUE;
		}
	}
	return TERM_CMD_CONTINUE;
}

static void TASK_telemetry_app(void *pvParameters) {
	TERMINAL_HANDLE *handle = (TERMINAL_HANDLE *)pvParameters;
	telemetry_app_state_t *state = (telemetry_app_state_t *)handle->currProgram->userData;
	char c = 0;

	TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);

	do {
		telemetry_app_draw(handle, state);
		xStreamBufferReceive(handle->currProgram->inputStream, &c, sizeof(c), pdMS_TO_TICKS(300));
	} while(c != CTRL_C);

	TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);
	vPortFree(state);
	TERM_killProgramm(handle);
}

uint8_t CMD_telemetry_main(TERMINAL_HANDLE *handle, uint8_t argCount, char **args) {
	(void)argCount;
	(void)args;

	telemetry_app_state_t *state = pvPortMalloc(sizeof(telemetry_app_state_t));
	if(state == NULL){
		ttprintf("Out of memory\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	state->view = TELE_VIEW_LAYOUT;
	state->slot = 0;
	state->picker_index = 0;
	state->picker_top = 0;
	state->live_index = 0;
	state->live_top = 0;
	state->status[0] = 0;

	TermProgram *prog = pvPortMalloc(sizeof(TermProgram));
	if(prog == NULL){
		vPortFree(state);
		ttprintf("Out of memory\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	prog->inputHandler = INPUT_telemetry_app;
	prog->args = NULL;
	prog->argCount = 0;
	prog->userData = state;

	TERM_sendVT100Code(handle, _VT100_RESET, 0);
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);

	if(xTaskCreate(TASK_telemetry_app, "telemetry", APP_STACK + 50, handle, tskIDLE_PRIORITY + 1, &prog->task) == pdFALSE){
		vPortFree(state);
		vPortFree(prog);
		ttprintf("Failed to start telemetry editor\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	TERM_attachProgramm(handle, prog);
	return TERM_CMD_EXIT_PROC_STARTED;
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* Interactive MIN session monitor                                            */
/* ─────────────────────────────────────────────────────────────────────────── */

#define CON_APP_STACK 350
#define CON_VIEW_OVERVIEW 0
#define CON_VIEW_SESSION 1
#define CON_VIEW_TRANSPORT 2
#define CON_VIEW_SOCKETS 3

typedef struct {
	uint8_t view;
	char status[48];
} con_app_state_t;

static const char *con_state_name(uint8_t state) {
	switch(state){
		case MIN_HANDSHAKE_STATE_LISTEN: return "LISTEN";
		case MIN_HANDSHAKE_STATE_SYN_RECEIVED: return "SYN-RECEIVED";
		case MIN_HANDSHAKE_STATE_ESTABLISHED: return "ESTABLISHED";
		default: return "UNKNOWN";
	}
}

static uint8_t con_connected_sockets(void) {
	uint8_t count = 0;
	for(uint8_t i = 0; i < NUM_MIN_CON; i++){
		if(socket_info[i].socket == SOCKET_CONNECTED) count++;
	}
	return count;
}

static void con_reset_stats(void) {
	min_ctx.transport_fifo.dropped_frames = 0;
	min_ctx.transport_fifo.spurious_acks = 0;
	min_ctx.transport_fifo.resets_received = 0;
	min_ctx.transport_fifo.sequence_mismatch_drop = 0;
	min_ctx.transport_fifo.n_frames_max = 0;
	min_ctx.transport_fifo.crc_fails = 0;
	min_time.resync = 0;
	min_handshake_reset_stats();
}

static void con_draw_header(TERMINAL_HANDLE *handle, con_app_state_t *state) {
	const char *green = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN);
	const char *yellow = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW);
	const char *cyan = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN);
	const char *reset = TERM_getVT100Code(_VT100_RESET_ATTRIB, 0);

	ttprintf("%s", EL);
	ttprintf("+-- MIN SESSION MONITOR ----------------------------------------------------+\r\n");
	ttprintf("%s", EL);
	ttprintf("| %s%sOverview%s  %s%sSession%s  %s%sTransport%s  %s%sSockets%s   %s[1-4]%s view  %s[r]%s reset  %s[q]%s quit\r\n",
		state->view == CON_VIEW_OVERVIEW ? green : cyan, state->view == CON_VIEW_OVERVIEW ? ">" : " ", reset,
		state->view == CON_VIEW_SESSION ? green : cyan, state->view == CON_VIEW_SESSION ? ">" : " ", reset,
		state->view == CON_VIEW_TRANSPORT ? green : cyan, state->view == CON_VIEW_TRANSPORT ? ">" : " ", reset,
		state->view == CON_VIEW_SOCKETS ? green : cyan, state->view == CON_VIEW_SOCKETS ? ">" : " ", reset,
		yellow, reset, yellow, reset, yellow, reset);
	ttprintf("%s", EL);
	ttprintf("+--------------------------------------------------------------------------+\r\n");
}

static void con_draw_overview(TERMINAL_HANDLE *handle, con_app_state_t *state, min_handshake_status_t *hs) {
	const char *cyan = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN);
	const char *green = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN);
	const char *yellow = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW);
	const char *red = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_RED);
	const char *reset = TERM_getVT100Code(_VT100_RESET_ATTRIB, 0);
	const char *state_color = hs->state == MIN_HANDSHAKE_STATE_ESTABLISHED ? green : yellow;

	ttprintf("%s", EL);
	ttprintf("| %sSESSION%s\r\n", cyan, reset);
	ttprintf("%s", EL);
	ttprintf("|   State       : %s%-14s%s  nonces %08X / %08X\r\n",
		state_color, con_state_name(hs->state), reset, hs->peer_nonce, hs->local_nonce);
	ttprintf("%s", EL);
	ttprintf("|   Handshakes  : SYN %u  OK %u  rejected %u  timeout %u  required %u\r\n",
		hs->syn_count, hs->established_count, hs->rejected_count, hs->timeout_count, hs->required_count);
	ttprintf("%s", EL);
	ttprintf("|   Sockets     : %u/%u connected\r\n", con_connected_sockets(), NUM_MIN_CON);
	ttprintf("%s", EL);
	ttprintf("| %sTRANSPORT%s\r\n", cyan, reset);
	ttprintf("%s", EL);
	ttprintf("|   Frames      : dropped %u  spurious ACK %u  resets %u  seq mismatch %u\r\n",
		min_ctx.transport_fifo.dropped_frames, min_ctx.transport_fifo.spurious_acks,
		min_ctx.transport_fifo.resets_received, min_ctx.transport_fifo.sequence_mismatch_drop);
	ttprintf("%s", EL);
	ttprintf("|   Link        : CRC %u  max frames %u  RX %u B  TX %u B\r\n",
		min_ctx.transport_fifo.crc_fails, min_ctx.transport_fifo.n_frames_max,
		uart_bytes_rx, uart_bytes_tx);
	ttprintf("%s", EL);
	ttprintf("|   Clock       : remote %u ms  diff %i ms  resync %u\r\n",
		min_time.remote, min_time.diff, min_time.resync);
	ttprintf("%s", EL);
	ttprintf("| %s", state->status[0] ? state->status : "Use [r] to reset counters; [q] to leave");
	ttprintf("%s\r\n", reset);
	ttprintf("%s", EL);
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void con_draw_session(TERMINAL_HANDLE *handle, con_app_state_t *state, min_handshake_status_t *hs) {
	const char *cyan = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN);
	const char *green = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN);
	const char *yellow = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW);
	const char *reset = TERM_getVT100Code(_VT100_RESET_ATTRIB, 0);
	const char *state_color = hs->state == MIN_HANDSHAKE_STATE_ESTABLISHED ? green : yellow;

	ttprintf("%s", EL);
	ttprintf("| %sHANDSHAKE SESSION%s\r\n", cyan, reset);
	ttprintf("%s", EL);
	ttprintf("|   State           : %s%s%s\r\n", state_color, con_state_name(hs->state), reset);
	ttprintf("%s", EL);
	ttprintf("|   Client nonce    : 0x%08X\r\n", hs->peer_nonce);
	ttprintf("%s", EL);
	ttprintf("|   Device nonce    : 0x%08X\r\n", hs->local_nonce);
	ttprintf("%s", EL);
	ttprintf("|   Valid SYN       : %u\r\n", hs->syn_count);
	ttprintf("%s", EL);
	ttprintf("|   Established     : %u\r\n", hs->established_count);
	ttprintf("%s", EL);
	ttprintf("|   Rejected frames : %u\r\n", hs->rejected_count);
	ttprintf("%s", EL);
	ttprintf("|   Timeouts        : %u\r\n", hs->timeout_count);
	ttprintf("%s", EL);
	ttprintf("|   Required sent   : %u\r\n", hs->required_count);
	ttprintf("%s", EL);
	ttprintf("|   Protocol        : MIN handshake v1\r\n");
	ttprintf("%s", EL);
	ttprintf("|   State machine   : LISTEN -> SYN-RECEIVED -> ESTABLISHED\r\n");
	ttprintf("%s", EL);
	ttprintf("| %s", state->status[0] ? state->status : "Nonces change on every new session");
	ttprintf("%s\r\n", reset);
	ttprintf("%s", EL);
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void con_draw_transport(TERMINAL_HANDLE *handle, con_app_state_t *state) {
	const char *cyan = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN);
	const char *reset = TERM_getVT100Code(_VT100_RESET_ATTRIB, 0);

	ttprintf("%s", EL);
	ttprintf("| %sTRANSPORT STATISTICS%s\r\n", cyan, reset);
	ttprintf("%s", EL);
	ttprintf("|   Dropped frames       : %u\r\n", min_ctx.transport_fifo.dropped_frames);
	ttprintf("%s", EL);
	ttprintf("|   Spurious ACKs        : %u\r\n", min_ctx.transport_fifo.spurious_acks);
	ttprintf("%s", EL);
	ttprintf("|   Resets received      : %u\r\n", min_ctx.transport_fifo.resets_received);
	ttprintf("%s", EL);
	ttprintf("|   Sequence mismatches  : %u\r\n", min_ctx.transport_fifo.sequence_mismatch_drop);
	ttprintf("%s", EL);
	ttprintf("|   Max frames in buffer : %u\r\n", min_ctx.transport_fifo.n_frames_max);
	ttprintf("%s", EL);
	ttprintf("|   CRC errors           : %u\r\n", min_ctx.transport_fifo.crc_fails);
	ttprintf("%s", EL);
	ttprintf("|   UART bytes RX/TX     : %u / %u\r\n", uart_bytes_rx, uart_bytes_tx);
	ttprintf("%s", EL);
	ttprintf("|   Remote clock         : %u ms\r\n", min_time.remote);
	ttprintf("%s", EL);
	ttprintf("|   Clock difference     : %i ms\r\n", min_time.diff);
	ttprintf("%s", EL);
	ttprintf("|   Clock resyncs        : %u\r\n", min_time.resync);
	ttprintf("%s", EL);
	ttprintf("| %s", state->status[0] ? state->status : "Counters are cumulative since boot");
	ttprintf("%s\r\n", reset);
	ttprintf("%s", EL);
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void con_draw_sockets(TERMINAL_HANDLE *handle, con_app_state_t *state) {
	const char *cyan = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_CYAN);
	const char *green = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_GREEN);
	const char *yellow = TERM_getVT100Code(_VT100_FOREGROUND_COLOR, _VT100_YELLOW);
	const char *reset = TERM_getVT100Code(_VT100_RESET_ATTRIB, 0);

	ttprintf("%s", EL);
	ttprintf("| %sCLI SOCKETS%s\r\n", cyan, reset);
	ttprintf("%s", EL);
	ttprintf("|   #  State        Peer\r\n");
	for(uint8_t i = 0; i < NUM_MIN_CON; i++){
		uint8_t connected = socket_info[i].socket == SOCKET_CONNECTED;
		ttprintf("%s", EL);
		ttprintf("|   %u  %s%-11s%s  %s\r\n", i,
			connected ? green : yellow, connected ? "CONNECTED" : "DISCONNECTED", reset,
			connected ? socket_info[i].info : "");
	}
	min_handshake_status_t hs;
	min_handshake_get_status(&hs);
	ttprintf("%s", EL);
	ttprintf("|   Handshake    : %s\r\n", con_state_name(hs.state));
	ttprintf("%s", EL);
	ttprintf("| %s", state->status[0] ? state->status : "Connect a host to open a CLI socket");
	ttprintf("%s\r\n", reset);
	ttprintf("%s", EL);
	ttprintf("+--------------------------------------------------------------------------+\r\n");
	ttprintf("\x1b[J");
}

static void con_app_draw(TERMINAL_HANDLE *handle, con_app_state_t *state) {
	min_handshake_status_t hs;
	min_handshake_get_status(&hs);
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);
	con_draw_header(handle, state);
	if(state->view == CON_VIEW_SESSION){
		con_draw_session(handle, state, &hs);
	}else if(state->view == CON_VIEW_TRANSPORT){
		con_draw_transport(handle, state);
	}else if(state->view == CON_VIEW_SOCKETS){
		con_draw_sockets(handle, state);
	}else{
		con_draw_overview(handle, state, &hs);
	}
}

static void con_set_view(TERMINAL_HANDLE *handle, con_app_state_t *state, uint8_t view) {
	if(state->view == view) return;
	state->view = view;
	state->status[0] = 0;
	/* Several views have shorter lines/rows than others. Clear the whole
	 * screen so old content cannot survive around the new page. */
	TERM_sendVT100Code(handle, _VT100_CLS, 0);
}

static uint8_t INPUT_con_app(TERMINAL_HANDLE *handle, uint16_t c) {
	if(handle->currProgram->inputStream == NULL) return TERM_CMD_EXIT_SUCCESS;
	con_app_state_t *state = (con_app_state_t *)handle->currProgram->userData;

	if(c == 'q' || c == CTRL_C){
		c = CTRL_C;
		xStreamBufferSend(handle->currProgram->inputStream, &c, 1, 20);
		return TERM_CMD_EXIT_SUCCESS;
	}

	switch(c){
		case '1': con_set_view(handle, state, CON_VIEW_OVERVIEW); break;
		case '2': con_set_view(handle, state, CON_VIEW_SESSION); break;
		case '3': con_set_view(handle, state, CON_VIEW_TRANSPORT); break;
		case '4': con_set_view(handle, state, CON_VIEW_SOCKETS); break;
		case 'v':
		case '\t':
			con_set_view(handle, state, (state->view + 1) % 4);
			break;
		case 'r':
			con_reset_stats();
			snprintf(state->status, sizeof(state->status), "Statistics reset");
			break;
		default:
			return TERM_CMD_CONTINUE;
	}
	return TERM_CMD_CONTINUE;
}

static void TASK_con_app(void *pvParameters) {
	TERMINAL_HANDLE *handle = (TERMINAL_HANDLE *)pvParameters;
	con_app_state_t *state = (con_app_state_t *)handle->currProgram->userData;
	char c = 0;

	TERM_sendVT100Code(handle, _VT100_CURSOR_DISABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);

	do {
		con_app_draw(handle, state);
		xStreamBufferReceive(handle->currProgram->inputStream, &c, sizeof(c), pdMS_TO_TICKS(250));
	} while(c != CTRL_C);

	TERM_sendVT100Code(handle, _VT100_CURSOR_ENABLE, 0);
	TERM_sendVT100Code(handle, _VT100_CLS, 0);
	vPortFree(state);
	TERM_killProgramm(handle);
}

static uint8_t con_start_app(TERMINAL_HANDLE *handle, uint8_t view) {
	con_app_state_t *state = pvPortMalloc(sizeof(con_app_state_t));
	if(state == NULL){
		ttprintf("Out of memory\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	state->view = view;
	state->status[0] = 0;

	TermProgram *prog = pvPortMalloc(sizeof(TermProgram));
	if(prog == NULL){
		vPortFree(state);
		ttprintf("Out of memory\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	prog->inputHandler = INPUT_con_app;
	prog->args = NULL;
	prog->argCount = 0;
	prog->userData = state;

	TERM_sendVT100Code(handle, _VT100_RESET, 0);
	TERM_sendVT100Code(handle, _VT100_CURSOR_POS1, 0);

	if(xTaskCreate(TASK_con_app, "conmon", CON_APP_STACK, handle, tskIDLE_PRIORITY + 1, &prog->task) == pdFALSE){
		vPortFree(state);
		vPortFree(prog);
		ttprintf("Failed to start MIN monitor\r\n");
		return TERM_CMD_EXIT_ERROR;
	}
	TERM_attachProgramm(handle, prog);
	return TERM_CMD_EXIT_PROC_STARTED;
}

uint8_t CMD_con_app(TERMINAL_HANDLE *handle, uint8_t argCount, char **args) {
	if(argCount == 0){
		return con_start_app(handle, CON_VIEW_OVERVIEW);
	}
	if(strcmp(args[0], "-?") == 0){
		ttprintf("Usage: con [app|overview|session|transport|sockets|info|numcon]\r\n"
			"  con             Open the interactive MIN session monitor\r\n"
			"  con session     Handshake state, nonces and counters\r\n"
			"  con transport   Transport, CRC and clock statistics\r\n"
			"  con sockets     CLI socket table\r\n"
			"  con info        Print connected client text summary\r\n"
			"  con numcon      Print connected client count\r\n");
		return TERM_CMD_EXIT_SUCCESS;
	}
	if(strcmp(args[0], "info") == 0){
		con_info(handle);
		return TERM_CMD_EXIT_SUCCESS;
	}
	if(strcmp(args[0], "numcon") == 0){
		con_numcon(handle);
		return TERM_CMD_EXIT_SUCCESS;
	}
	if(strcmp(args[0], "session") == 0 || strcmp(args[0], "handshake") == 0){
		return con_start_app(handle, CON_VIEW_SESSION);
	}
	if(strcmp(args[0], "transport") == 0 || strcmp(args[0], "min") == 0){
		return con_start_app(handle, CON_VIEW_TRANSPORT);
	}
	if(strcmp(args[0], "sockets") == 0){
		return con_start_app(handle, CON_VIEW_SOCKETS);
	}
	if(strcmp(args[0], "app") == 0 || strcmp(args[0], "overview") == 0){
		return con_start_app(handle, CON_VIEW_OVERVIEW);
	}
	ttprintf("Unknown con view '%s'. Try 'con -?'\r\n", args[0]);
	return TERM_CMD_EXIT_ERROR;
}
