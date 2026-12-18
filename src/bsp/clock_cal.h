/*
 * Measurement of the timer clock against the 32.768 kHz crystal (LSE).
 *
 * Neither PLL source is a crystal. On the board used for the tests, the HSI is
 * 0.26 % fast and the HSE (ST-LINK clock) 1.6 %, both wandering by hundreds of
 * ppm within seconds. TIM16 captures the LSE edges with the same clock as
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
 * false if there is no new window since *seen, owned by the caller. Must be called
 * at a higher interrupt priority than TIM16. Applying every window, without gap, is what keeps the accumulated
 * time error bounded.
 */
bool clock_cal_fetch(uint32_t *seen, uint32_t *ticks);

/* Average error of the board clock in ppm, > 0 when it runs fast. */
float clock_cal_ppm(void);

/* Number of windows measured so far. */
uint32_t clock_cal_windows(void);

#endif
