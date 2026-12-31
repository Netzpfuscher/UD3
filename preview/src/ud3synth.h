#ifndef UD3SYNTH_H
#define UD3SYNTH_H

#include <stdint.h>

/*
 * Version of the interface below (the WebAssembly exports, the memory they use and the meaning of their data; written
 * down in ../README.md). Raise it when an export is removed or changes its meaning, or when the page needs a new one:
 * Teslaterm only loads engines whose number it knows. Firmware changes that only change the sound don't raise it.
 */
#define UD3SYNTH_ABI_VERSION 1

/* Public API of the UD3 synth preview (also the WebAssembly exports) */
uint32_t ud3synth_abi_version(void);
int ud3synth_init(uint32_t sampleRate);
/* Ontime (param "pw") in µs: the MIDI synth scales every note's ontime from this */
void ud3synth_set_ontime(uint32_t microseconds);
/* Volume (param "vol"), 0..MAX_VOL */
void ud3synth_set_volume(uint32_t volume);
void ud3synth_set_gain(float gain);
/* A MIDI channel message, handled at the start of the next 1 ms tick */
void ud3synth_midi(uint8_t status, uint8_t data1, uint8_t data2);
/* Raw MIDI bytes as in a MIN_ID_MIDI frame (running status etc. handled by the firmware) */
void ud3synth_midi_bytes(uint8_t *bytes, uint32_t len);
/* One MIN_ID_VMS frame payload, as Teslaterm sends it to a coil */
void ud3synth_vms(uint8_t *payload, uint32_t len);
void ud3synth_vms_clear(void);
/* Renders mono float samples; returns the number of frames */
uint32_t ud3synth_render(float *out, uint32_t frames);
/* IDs of the running VMS blocks (0xffff = built-in default block) */
uint32_t ud3synth_active_blocks(uint16_t *out, uint32_t max);
uint32_t ud3synth_any_voice_on(void);
uint32_t ud3synth_voice_values(int32_t *out);
uint64_t ud3synth_time_ms(void);
/* Alarms the firmware logged (e.g. rejected VMS frames) */
uint32_t ud3synth_alarm_count(void);
int32_t ud3synth_alarm(uint32_t index, char *out, uint32_t max);
/* One terminal command line as Teslaterm sends it ("set pw 120", "tr start", "kill set", "oneshot ..."), run with the
 * firmware's own command functions; other commands are ignored (returns 0) */
int32_t ud3synth_command(const char *line);
/* MIN_ID_SYNTH: SYNTH_CMD_FLUSH 1, SYNTH_CMD_SID 2, SYNTH_CMD_MIDI 3, SYNTH_CMD_OFF 4 */
void ud3synth_synth(uint8_t command);
void ud3synth_sid_payload(uint8_t *payload, uint32_t len);
void ud3synth_sid_frame(uint8_t *registers, uint32_t delayMs);
/* 4 KiB of memory for passing data in from JavaScript */
uint8_t *ud3synth_scratch(void);
/* 8192 floats ud3synth_render can write to, for JavaScript */
float *ud3synth_output(void);

#endif
