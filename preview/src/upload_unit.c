/*
 * Compiles the UD3's tsk_min.c unchanged to use its VMS upload handler (min_vms): the preview loads the map with the
 * exact same packets and code path as a real coil. Everything else in tsk_min.c (UART, sockets, ...) is never called.
 */
#include "tasks/tsk_min.c"

void ud3synth_vms_write(uint8_t *payload, uint8_t len) {
    min_vms(payload, len);
}
