/*
 * The simulator's hardware stand-ins (simulator/sim_hw.c), unchanged, except that its pulse timer control register is
 * replaced by the one in synth.c (which knows whether a pulse is loaded and drops it when the timer is stopped).
 */
#define interrupterTimebase_WriteControlRegister ud3synth_sim_hw_WriteControlRegister
#define interrupterTimebase_ReadControlRegister ud3synth_sim_hw_ReadControlRegister
#include "sim_hw.c"
