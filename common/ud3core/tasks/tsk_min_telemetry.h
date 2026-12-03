/**
 * @file tsk_min_telemetry.h
 * @brief Registrable telemetry stream over MIN.
 */

#if !defined(tsk_min_telemetry_H)
#define tsk_min_telemetry_H

#include <stdint.h>

/** Wire type of a registered telemetry value. */
typedef enum {
	MIN_TELEMETRY_U8 = 0,
	MIN_TELEMETRY_U16 = 1,
	MIN_TELEMETRY_U32 = 2,
	MIN_TELEMETRY_I8 = 3,
	MIN_TELEMETRY_I16 = 4,
	MIN_TELEMETRY_I32 = 5,
	MIN_TELEMETRY_FLOAT = 6,
	MIN_TELEMETRY_STRING = 7, //!< NUL-terminated UTF-8 string, fixed capacity
	MIN_TELEMETRY_BUFFER = 8, //!< Raw byte buffer, fixed size
} min_telemetry_type_t;

/** One registered telemetry value; entries form a linked list. */
typedef struct min_telemetry_entry {
	uint8_t id;               //!< Stable metadata/value ID (registration order)
	uint8_t frame_id;         //!< Value frame that carries this entry
	uint8_t offset;           //!< Offset in the value frame data (after frame_id)
	uint8_t size;             //!< Wire size in bytes
	min_telemetry_type_t type;
	const char *name;         //!< Persistent name string
	const char *unit;         //!< Persistent unit string
	int32_t divider;          //!< Fixed-point divisor; 1 = raw
	const void *value;        //!< Persistent pointer to the variable
	struct min_telemetry_entry *next;
} min_telemetry_entry_t;

/** Register the built-in tt.n.* telemetry values. Called once at startup. */
void min_telemetry_init(void);

/**
 * @brief Register an additional telemetry value.
 *
 * Names and units must stay valid for the lifetime of the firmware. The value
 * pointer must point to a variable of the given type. For scalar types pass 0
 * for size; for STRING/BUFFER pass the buffer capacity in bytes. A single
 * value must fit in one telemetry frame (currently 180 bytes). Strings must be
 * NUL-terminated within that capacity.
 *
 * @return The new entry, or NULL if the frame/ID/size limit was reached or
 *         memory allocation failed.
 */
min_telemetry_entry_t *min_telemetry_register(const char *name, min_telemetry_type_t type,
	const char *unit, int32_t divider, const void *value, uint16_t size);

/**
 * @brief Queue removal of a telemetry entry.
 *
 * The overlay service performs the removal, rebuilds the ID/frame/offset
 * layout, sends fresh metadata, and restarts streaming if it was active.
 * The pointer stays owned by the telemetry module until the service runs.
 * Only one removal can be queued at a time.
 *
 * @return 1 if queued, 0 if the entry is invalid or another removal is queued.
 */
uint8_t min_telemetry_unregister(min_telemetry_entry_t *entry);

/** Handle a MIN_ID_TELEMETRY command frame. */
void min_telemetry_process_command(uint8_t *payload, uint8_t len);

/** Service metadata and periodic value frames from the overlay task. */
void min_telemetry_service(void);

/** Stop streaming and cancel a metadata response for a new host session. */
void min_telemetry_session_reset(void);

/** Whether the new telemetry stream is enabled (legacy gauge output is then suppressed). */
uint8_t min_telemetry_stream_enabled(void);

#endif
