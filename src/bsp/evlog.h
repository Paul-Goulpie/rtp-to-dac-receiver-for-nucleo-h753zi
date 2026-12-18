/*
 * Small event log, usable from any context (tasks and interrupts).
 */
#ifndef EVLOG_H
#define EVLOG_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    EV_BOOT,
    EV_CLOCK_CAL,      /* a: board clock error, ppm */
    EV_ETH_INIT,       /* a: 0 ok, else error */
    EV_LINK_UP,        /* a: Mbit/s, b: full duplex */
    EV_LINK_DOWN,
    EV_IP_ADDR,        /* a: IPv4 address */
    EV_RTP_LISTEN,     /* a: group or 0, b: port */
    EV_RTP_STOPPED,
    EV_IGMP_ERROR,     /* a: group, b: lwIP error */
    EV_STREAM_START,   /* a: ssrc, b: samples per packet */
    EV_STREAM_TIMEOUT,
    EV_RESYNC,         /* a: reason, b: margin before, samples */
    EV_AUDIO_DMA_ERR,  /* a: LISR */
    EV_ETH_DMA_ERR,    /* a: DMACSR */
    EV_PTP_ON,         /* a: domain */
    EV_PTP_OFF,
    EV_PTP_MASTER,     /* a, b: clock identity */
    EV_PTP_NO_MASTER,
    EV_PTP_LOCKED,     /* a: crystal correction, ppm, b: path delay, ns */
    EV_PTP_UNLOCKED,
    EV_CLOCK_PTP,      /* the channel follows the PTP time */
    EV_CLOCK_ADAPTIVE, /* the channel follows its sender again */
} ev_id_t;

typedef struct {
    uint32_t time_us;
    uint32_t a;
    uint32_t b;
    uint8_t  id;
    uint8_t  channel; /* 1, 2, or 0 when not related to a channel */
} ev_t;

void ev_log_channel(ev_id_t id, uint32_t channel, uint32_t a, uint32_t b);

static inline void ev_log(ev_id_t id, uint32_t a, uint32_t b)
{
    ev_log_channel(id, 0, a, b);
}

/*
 * Copy the event at *cursor and advance it. Returns false when there is none.
 * Old events are skipped if they were overwritten.
 */
bool ev_next(uint32_t *cursor, ev_t *out);

#endif
