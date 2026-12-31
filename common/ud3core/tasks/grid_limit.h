/*
 * UD3 - Grid / fuse current limiter
 *
 * Copyright (c) 2026 Jens Kerrinnes
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is furnished to do
 * so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/**
 * @file grid_limit.h
 * @brief Mains breaker / fuse current limiter
 *
 * The limiter takes the measured average rectified bus current (CT2, between
 * the rectifier and the bus capacitors) and converts it to the RMS line current
 * per phase for the configured supply (single phase, single phase voltage
 * doubler, three phase) and line current form factor. No voltage, power factor
 * or efficiency is involved. It turns the primary current limit of the pulses
 * down (between min_tr_current and max_tr_current) to stay below the continuous
 * limit: notes get quieter, their timing and duty stay. If that is not enough
 * at min_tr_current, it stops with an alarm and the fuse fault. It also models
 * the configured breaker type (IEC 60898 A/B/C/D or UL 489): a thermal model
 * for the slow trip and a level for the instant (magnetic) trip, so the coil
 * stops before the breaker does.
 */

#if !defined(GRID_LIMIT_H)
#define GRID_LIMIT_H

#include <stdint.h>

/* configuration.grid_breaker */
#define GRID_BREAKER_A  0
#define GRID_BREAKER_B  1
#define GRID_BREAKER_C  2
#define GRID_BREAKER_D  3
#define GRID_BREAKER_US 4

/* configuration.grid_supply */
#define GRID_SUPPLY_SINGLE  0
#define GRID_SUPPLY_DOUBLER 1
#define GRID_SUPPLY_THREE   2

/**
 * @brief Name of the configured breaker type, for the terminal
 */
const char *grid_regulator_breaker_name(void);

/**
 * @brief Name of the configured supply type, for the terminal
 */
const char *grid_regulator_supply_name(void);

/**
 * @brief Line current form factor in use, x100 (configured, or typical for the supply)
 */
uint16_t grid_regulator_form_x100(void);

/**
 * @brief Run the grid limiter (call once every 100 ms)
 */
void grid_regulator_update(void);

/**
 * @brief Clear the limiter state, I2t accumulator and trip latch
 */
void grid_regulator_reset(void);

/**
 * @brief Current scale, 0..1000 (1000 = unlimited): the top of the pulses' current limit as a fraction of
 * max_tr_current (QCW coils: of the ramp top); 0 while tripped
 */
uint16_t grid_regulator_get_scale(void);

/**
 * @brief Highest current limit a pulse may get now, in DAC counts (max_tr_cl_dac_val scaled, at least
 * min_tr_cl_dac_val)
 */
uint8_t grid_regulator_cap_dac(void);

/**
 * @brief True while the I2t/severe-overload trip is latched
 */
uint8_t grid_regulator_is_tripped(void);

#endif
