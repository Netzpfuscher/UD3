/**
 * @file tsk_min_signals.h
 * @brief Hardware signal metadata and state streaming over MIN.
 */

#if !defined(tsk_min_signals_H)
#define tsk_min_signals_H

#include <stdint.h>

/**
 * @brief Handle a MIN_ID_SIGNALS command frame.
 */
void min_signals_process_command(uint8_t *payload, uint8_t len);

/**
 * @brief Service queued signal metadata/value transmissions.
 * Called from the overlay task at a 100 ms cadence.
 */
void min_signals_service(void);

/**
 * @brief Stop signal streaming and forget host-specific state.
 */
void min_signals_session_reset(void);

#endif
