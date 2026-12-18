/*
 * PTP slave (IEEE 1588-2008, ordinary clock that never becomes master), with
 * the end-to-end delay mechanism, one-step and two-step masters.
 *
 * Portable code: no RTOS, no register access. Messages and timestamps come in,
 * clock adjustments go out through ptp_clock_ops_t. The same file runs on the
 * target and in the host tests. Calls must be serialized by the caller.
 *
 * Times are nanoseconds of the PTP timescale.
 */
#ifndef PTP_CORE_H
#define PTP_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define PTP_EVENT_PORT      319u
#define PTP_GENERAL_PORT    320u
#define PTP_DELAY_REQ_LEN   44u
#define PTP_MASTERS         4u /* candidates followed at the same time */
#define PTP_DELAY_HISTORY   8u

typedef enum {
    PTP_OFF,
    PTP_LISTENING, /* no master */
    PTP_ACQUIRING, /* measuring the rate and the path delay */
    PTP_TRACKING,  /* the clock is usable only when 'locked' is set too */
} ptp_state_t;

typedef struct {
    void (*step)(int64_t delta_ns); /* add to the clock */
    void (*rate)(int32_t ppb);      /* > 0: faster than its crystal */
} ptp_clock_ops_t;

/* Announced by a master, in the comparison order of the standard */
typedef struct {
    uint8_t  priority1;
    uint8_t  clock_class;
    uint8_t  accuracy;
    uint16_t variance;
    uint8_t  priority2;
    uint8_t  identity[8]; /* grandmaster */
    uint16_t steps_removed;
} ptp_dataset_t;

typedef struct {
    bool          used;
    uint8_t       port[10]; /* source port identity */
    ptp_dataset_t data;
    uint32_t      last_ms;
    uint32_t      timeout_ms;
    uint32_t      count;
} ptp_master_t;

typedef struct {
    uint32_t syncs;        /* measurements completed */
    uint32_t delays;
    uint32_t malformed;
    uint32_t no_timestamp; /* event messages the hardware did not date */
    uint32_t spikes;       /* measurements ignored */
    uint32_t steps;
} ptp_stats_t;

typedef struct {
    const ptp_clock_ops_t *ops;
    uint8_t     identity[8];
    uint8_t     domain;
    ptp_state_t state;
    bool        locked;

    ptp_master_t masters[PTP_MASTERS];
    int          best; /* index in masters, or -1 */

    /* --- Sync, Follow_Up --- */
    bool     sync_wait; /* two-step: Follow_Up expected */
    uint16_t sync_seq;
    int64_t  sync_rx;   /* t2, correction of the Sync removed */
    uint32_t sync_ms;   /* last Sync */
    uint32_t sync_timeout_ms;
    bool     have_diff;
    int64_t  diff;      /* last t2 - t1 */
    int64_t  last_t1;

    /* --- Delay_Req, Delay_Resp --- */
    uint16_t delay_seq;
    bool     have_t3, have_t4;
    int64_t  t3, t4;
    uint32_t delay_next_ms; /* 0: no request yet */
    uint32_t delay_period_ms;
    int64_t  delays[PTP_DELAY_HISTORY];
    uint32_t delay_count;
    int64_t  delay; /* median, one way */
    uint32_t seed;

    /* --- servo --- */
    bool     have_first;
    int64_t  first_diff, first_t1; /* rate measurement */
    int64_t  offset;  /* last, slave - master */
    float    noise;   /* mean absolute offset, ns */
    float    integ;   /* ppb */
    float    tracked; /* seconds in PTP_TRACKING */
    uint32_t spike_run;

    ptp_stats_t stats;
} ptp_core_t;

void ptp_core_init(ptp_core_t *c, const ptp_clock_ops_t *ops, const uint8_t identity[8],
                   uint8_t domain);

/* One message of either port. rx_ts: reception time, NULL if unknown. */
void ptp_core_rx(ptp_core_t *c, const uint8_t *msg, uint32_t len, const int64_t *rx_ts,
                 uint32_t now_ms);

/* Timeouts, to call a few times per second at least. */
void ptp_core_poll(ptp_core_t *c, uint32_t now_ms);

/*
 * When a Delay_Req is due, build it and return true. Send it, then give its
 * transmission time, before or after the answer comes.
 */
bool ptp_core_delay_req(ptp_core_t *c, uint8_t msg[PTP_DELAY_REQ_LEN], uint32_t now_ms);
void ptp_core_delay_sent(ptp_core_t *c, int64_t t3);

/* Current master, NULL if none */
const ptp_master_t *ptp_core_master(const ptp_core_t *c);

#endif
