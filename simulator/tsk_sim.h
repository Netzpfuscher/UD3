#ifndef tsk_sim_H
#define tsk_sim_H

#include <stdint.h>


void tsk_sim_Start();

#include "SignalGenerator.h"
/* UD3SIM_BUS_MODEL=pulses: fires the signal generator's pulses (as the pulse timer ISR would) and models the bus
 * current from them; returns 0 if that model is off (called from simulator_process_audio) */
int sim_bus_pulses_consume(SigGen_taskData_t *data, SigGen_pulseData_t *readPulse);




#endif