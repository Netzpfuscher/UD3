/*
 * Compiles the UD3's SignalGenerator.c unchanged, but makes its task loop callable one iteration at a time.
 *
 * SigGen_task() is "while(1) { vTaskDelay(1); ...generate pulses... }". On the UD3 the RTOS wakes it every tick. Here
 * vTaskDelay is replaced by a macro that returns from the task on the second call: entering the task runs exactly one
 * loop iteration (one RTOS tick) and then returns to the wrapper. All task state lives in globals/taskData, so
 * re-entering from the top is equivalent to continuing after the delay.
 *
 * task.h is included first so its prototype of vTaskDelay is not affected by the macro.
 */
#include "FreeRTOS.h"
#include "task.h"

static int ud3synth_siggenDelayCalls;

#define vTaskDelay(ticks) if (ud3synth_siggenDelayCalls++ > 0) return

#include "SignalGenerator.c"

#undef vTaskDelay

/** Runs one tick of the signal generator task */
void ud3synth_siggen_tick(void) {
    if (taskData == NULL) {
        return;
    }
    ud3synth_siggenDelayCalls = 0;
    SigGen_task(taskData);
}

/** The pulse ring buffer the task fills (the hardware timer ISR empties it on the UD3) */
SigGen_taskData_t *ud3synth_siggen_data(void) {
    return taskData;
}
