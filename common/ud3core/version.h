/**
 * @file version.h
 * @brief Protocol version and capability declarations for UD3 firmware
 *
 * This file defines the communication protocol version and firmware capabilities
 * advertised to host applications during connection. The version array is transmitted
 * as part of the initial handshake, allowing clients (Teslaterm, UD3-node) to detect
 * firmware features and adjust their behavior accordingly.
 *
 * Key information:
 * - **Protocol version**: Major.minor version (currently 3.0)
 * - **Build timestamp**: Compile date and time
 * - **Timing parameters**: Timebase and count direction
 * - **Feature flags**: Supported optional features
 *
 * Version history:
 * - Protocol 3.0: Added MIN multi-client support, SID support, no-telemetry mode
 * - Protocol 2.x: Legacy single-client protocol
 *
 * @note Version strings parsed by host software - format must remain compatible
 * @note Changes to protocol require incrementing protocol version number
 */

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

#if !defined(version_H)
#define version_H

/**
 * @brief Firmware version and capability strings
 *
 * Array of key=value strings transmitted during connection handshake. Host applications
 * parse these strings to determine firmware capabilities and adjust their behavior.
 *
 * String format: "key=value"
 *
 * Defined capabilities:
 * - **protocol**: Communication protocol version (major.minor format)
 * - **build_time**: Firmware compilation timestamp (MMM DD YYYY;HH:MM:SS)
 * - **timebase**: Microseconds per timer tick (1000 = 1ms ticks)
 * - **time_count**: Timer count direction ("up" or "down")
 * - **notelemetry_supported**: Can disable telemetry transmission (1 = yes, 0 = no)
 * - **min_sid_support**: SID (C64 audio) playback over MIN protocol support (1 = yes, 0 = no)
 * - **vms_range_scale**: VMS variable block parameters carry a scale code in bits 6-7 (1 = yes)
 * - **vms_portamento**: VMS portamento (known values portamento = 41, portamentoSpeed = 42, CC_5 = 43) (1 = yes)
 * - **vms_delay_block**: VMS jumps run at once whatever their period, and block type VMS_DELAY = 6 (wait periodMs, then the next blocks) (1 = yes)
 * - **vms_burst**: VMS known value burstLength = 44, a pulse-counted burst (x1000000 like HyperVoice_Count: N main pulses, then quiet; 0 = off) (1 = yes)
 * - **vms_noise_depth**: the VMS noise percentage is the depth of the random period offset (100 % = the old noise, 50 % = half the offset, 0 = none); before, any percentage above a pitch-dependent few % sounded the same (1 = yes)
 * - **midi_vel_gain**: note-on velocity x1.27, clipped at 127 (velocity 100 = full volume), all MIDI notes, not SID (1 = yes)
 * - **tune_data**: "tune sweep" sends its points and peaks as frames TT_TUNE_START/POINT/END (18-20), "tune stop" (1 = yes)
 * - **fw_version**, **fw_build**, **fw_commit**, **fw_ahead**, **fw_dirty**: the firmware version (version_info.h)
 * - **hw_target** (TQFP, QFN, SIM), **hw_chip** (PSoC part), **hw_rev** (strap-detected board revision bits, TQFP
 *   only, else "unknown"; in the simulator only with UD3SIM_HW_REV_BITS; filled in by version_update() before the
 *   list is sent). 1 or 2: the board reports that revision and the hw_rev setting is fixed to it (not in config_get,
 *   "set hw_rev" refused); 0, 3..63 or "unknown": no known revision reported, hw_rev is an ordinary setting
 *
 * @note Adding new capability flags is backward-compatible (old clients ignore unknown keys)
 * @note Changing protocol version requires client updates for compatibility
 */
#include "version_info.h"
#include "system.h"

/** "hw_rev=<bits>", detected at run time (version_update) */
static char version_hw_rev[16] = "hw_rev=unknown";

/** Fills in the run-time feature strings; call before sending the list */
static inline void version_update(void){
#if defined(IS_TQFP) || defined(SIMULATOR)
#ifdef SIMULATOR
    if(!sim_hw_rev_bits_set()) return;   //straps faked with UD3SIM_HW_REV_BITS only
#endif
    uint8_t bits = SYS_detect_hw_rev();   //0..63
    char * p = version_hw_rev + 7;        //after "hw_rev="
    if(bits >= 10) *p++ = '0' + bits / 10;
    *p++ = '0' + bits % 10;
    *p = '\0';
#endif
}

static const char *version[] = {
	"protocol=3.0",                                  /**< Protocol version 3.0 (MIN multi-client) */
	"build_time=" UD3_BUILD_DATE ";" UD3_BUILD_TIME, /**< Build timestamp (one for the whole build, version_info.h) */
	"timebase=1000",                                 /**< 1ms (1000µs) timer resolution */
	"time_count=up",                                 /**< Timer counts upward from 0 */
	"notelemetry_supported=1",                       /**< Supports disabling telemetry (TT_NO_TELEMETRY) */
	"min_sid_support=1",                             /**< SID (Commodore 64) audio playback over MIN protrocol supported */
	"min_handshake=1",                               /**< Versioned three-way MIN session handshake */
	"vms_range_scale=1",                             /**< VMS variable parameters: scale code in bits 6-7 (x1/x1000/x10000) */
	"vms_portamento=1",                              /**< VMS portamento: known values portamento, portamentoSpeed, CC_5 */
	"vms_delay_block=1",                             /**< VMS: jumps run at once, block type VMS_DELAY (6) */
	"vms_burst=1",                                   /**< VMS: known value burstLength (44), pulse-counted burst */
	"vms_noise_depth=1",                             /**< VMS: noise percentage = depth of the period randomness */
	"midi_vel_gain=1",                               /**< MIDI note-on velocity x1.27, clipped at 127 */
	"tune_data=1",                                   /**< tune sweep / tune stop: sweep points and peaks as data */
	"watchdog_soft=1",                               /**< watchdog 0: link silence pauses the output, keepalives resume it */
	"fw_version=" UD3_FW_VERSION,                    /**< release this build is or is based on (X.Y.Z) */
	"fw_build=" UD3_FW_BUILD,                        /**< "release" (release script, clean, on the tag) or "custom" */
	"fw_commit=" UD3_FW_COMMIT,                      /**< short commit hash or "unknown" */
	"fw_ahead=" UD3_FW_AHEAD,                        /**< commits after the release tag or "unknown" */
	"fw_dirty=" UD3_FW_DIRTY,                        /**< 1: tracked files were modified, 0, "unknown" */
	"hw_target=" UD3_HW_TARGET,                      /**< TQFP, QFN or SIM */
	"hw_chip=" UD3_HW_CHIP,                          /**< PSoC part the build is for ("SIM" in the simulator) */
	version_hw_rev                                   /**< board revision bits (TQFP) or "unknown" */
};

#endif
