/*
 * PTP service: lwIP sockets, MAC timestamps and settings around ptp_core.
 * 'make PTP=0' builds without it; ptp_enable() starts and stops it at run time.
 */
#ifndef PTP_H
#define PTP_H

#include <stdbool.h>
#include <stdint.h>

#include "ptp_core.h"

typedef struct {
    bool        enabled;
    uint8_t     domain;
    ptp_state_t state;
    bool        locked;
    bool        has_master;
    uint8_t     master[8];       /* clock identity of the port we listen to */
    uint32_t    master_ip;       /* network order, 0 if unknown */
    uint8_t     grandmaster[8];
    uint32_t    seconds;         /* current time */
    float       offset_ns;
    float       noise_ns;        /* mean absolute offset */
    float       delay_ns;
    float       ppb;             /* rate correction of the crystal */
    ptp_stats_t stats;
} ptp_status_t;

/* These take the lwIP core lock */
bool ptp_enable(bool on); /* false if lwIP refused */
void ptp_set_domain(uint8_t domain);
void ptp_get(ptp_status_t *out);
void ptp_reset_stats(void);

/* From one low priority task, every 100 ms, once the MAC is initialized */
void ptp_poll(void);

/*
 * Current time as a 48 kHz RTP timestamp, the way AES67 defines it for a media clock
 * offset of 0: samples since the PTP epoch, modulo 2^32. False when not locked.
 */
bool ptp_media_clock(uint32_t *samples, float *frac);

const char *ptp_state_name(const ptp_status_t *s);

#endif
