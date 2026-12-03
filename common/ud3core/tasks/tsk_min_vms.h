/**
 * @file tsk_min_vms.h
 * @brief VMS preset upload and readback over MIN.
 */

#if !defined(tsk_min_vms_H)
#define tsk_min_vms_H

#include <stdint.h>

/**
 * @brief Handle a MIN_ID_VMS upload or readback command frame.
 */
void min_vms(uint8_t *payload, uint8_t len);

/**
 * @brief Service queued VMS readback transmissions from the overlay task.
 */
void min_vms_readback_service(void);

/**
 * @brief Cancel an incomplete upload/readback and discard buffered flash writes.
 */
void min_vms_session_reset(void);

#endif
