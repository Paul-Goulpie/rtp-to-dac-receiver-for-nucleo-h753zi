/*
 * PTP time: the timestamp counter of the Ethernet MAC, which also dates the
 * messages on the wire.
 *
 * It counts HCLK, as bad as a clock can be (see clock_cal.h), so it gets the same
 * treatment as the audio: every measurement against the LSE crystal corrects
 * its rate. The PTP servo only has to correct the crystal.
 */
#ifndef PTP_CLOCK_H
#define PTP_CLOCK_H

#include <stdint.h>

#include "ptp_core.h"

extern const ptp_clock_ops_t ptp_clock_ops;

/* The time restarts from 0. Stopping it also stops the message timestamps. */
void ptp_clock_start(void);
void ptp_clock_stop(void);

void ptp_clock_read(uint32_t *sec, uint32_t *ns);

/* From the clock calibration interrupt: timer ticks in the last window */
void ptp_clock_window(uint32_t ticks);

#endif
