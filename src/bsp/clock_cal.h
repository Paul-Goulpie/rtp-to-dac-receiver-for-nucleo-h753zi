/*
 * Measurement of the timer clock against the 32.768 kHz crystal (LSE).
 *
 * The 8 MHz HSE of the Nucleo comes from the ST-LINK and behaves like an RC
 * oscillator: 1.6 % fast on the board used for the tests, wandering by hundreds
 * of ppm within a second. TIM16 captures the LSE edges with the same clock as
 * the sample timer, so each 4 ms window gives the real length of a tick.
 */
#ifndef CLOCK_CAL_H
#define CLOCK_CAL_H

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"

#define CLOCK_CAL_CAPTURES  16u    /* per window: 3.9 ms */
#define CLOCK_CAL_EDGES     8u     /* LSE periods per capture */
#define CLOCK_CAL_TICKS     46875u /* nominal timer ticks per capture */
#define CLOCK_CAL_NOMINAL   (CLOCK_CAL_CAPTURES * CLOCK_CAL_TICKS)

void clock_cal_init(void);

/* Start the captures once the crystal is stable. Returns true when running. */
bool clock_cal_poll(void);

/*
 * Timer ticks in the last window, to compare with CLOCK_CAL_NOMINAL. Returns
 * false if there is no new window. Single caller, at a higher interrupt priority
 * than TIM16. Applying every window, without gap, is what keeps the accumulated
 * time error bounded.
 */
bool clock_cal_fetch(uint32_t *ticks);

/* Average error of the board clock in ppm, > 0 when it runs fast. */
float clock_cal_ppm(void);

/* Number of windows measured so far. */
uint32_t clock_cal_windows(void);

#endif
