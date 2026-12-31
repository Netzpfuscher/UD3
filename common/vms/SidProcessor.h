/**
 * @file SidProcessor.h
 * @brief SID chip emulation and ADSR envelope processing
 *
 * Emulates the Commodore 64 SID (Sound Interface Device) chip's audio synthesis.
 * Processes SID frames to update voice frequencies, waveform flags, and ADSR
 * envelope states. Runs ADSR envelope generator for all three SID voices.
 */

#ifndef SIDPROC_INC
#define SIDPROC_INC

#include <stdint.h>
#include "tasks/tsk_sid.h"

/**
 * @brief Reset SID processor state
 *
 * Resets all SID channels to silent state by clearing flags and frequencies.
 * The frame queue stays (see SidProcessor_flush).
 */
void SidProcessor_resetSid();

/**
 * @brief Flush (SYNTH_CMD_FLUSH: pause, stop, seek): empty the SID frame queue and silence all channels at once
 *
 * Called by the MIN task, the only task that queues frames. Increments SidProcessor_flushCount: a frame that tsk_sid
 * had already taken from the queue (flushCount of the frame older) is not played, and tsk_sid takes the first frame
 * after the flush as soon as it comes (no wait for the time stamp of a frame from before the flush).
 */
void SidProcessor_flush();

/** @brief Number of flushes so far (SIDFrame_t.flushCount of the frames queued since the last one) */
extern volatile uint32_t SidProcessor_flushCount;

/**
 * @brief Run ADSR envelope generators
 *
 * Updates envelope state (attack, decay, sustain, release) for all SID channels.
 * Should be called periodically (typically at MIDI_ISR_Hz rate) to advance
 * envelope phases.
 */
void SidProcessor_runADSR();

/**
 * @brief Get SID channel data array
 *
 * Returns pointer to the internal channel data array for all SID voices.
 * Used by SidFilter and telemetry to access current voice state.
 *
 * @return Pointer to array of N_SIDCHANNEL channel data structures
 */
SIDChannelData_t *SID_getChannelData();

/**
 * @brief Get waveform name for channel
 *
 * Returns human-readable name of the current waveform based on channel flags.
 *
 * @param data Pointer to channel data structure
 * @return Waveform name string ("NOISE", "SQUARE", "SAWTOOTH", "TRIANGLE", or "?")
 */
const char *SID_getWaveName(SIDChannelData_t *data);

/**
 * @brief Handle incoming SID frame
 *
 * Processes a SID frame from the queue, updating all channel parameters
 * (frequency, waveform, ADSR, pulse width, filter). If frame is NULL,
 * triggers SID reset due to timeout.
 *
 * @param frame Pointer to SID frame structure, or NULL for timeout reset
 */
void SidProcessor_handleFrame(SIDFrame_t *frame);
    
#endif