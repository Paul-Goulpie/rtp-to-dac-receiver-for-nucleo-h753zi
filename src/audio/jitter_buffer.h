/*
 * Jitter buffer with adaptive clock recovery.
 *
 * Portable code: no RTOS, no register access. The same file runs on the target
 * and in the host simulation (tests/host).
 *
 * The ring is read directly by the DAC DMA. All positions are absolute 32-bit
 * sample counters; the ring index is the position modulo JB_SIZE.
 *
 * Calls must be serialized by the caller (the target masks the audio interrupt
 * around task-level calls).
 */
#ifndef JITTER_BUFFER_H
#define JITTER_BUFFER_H

#include <stdbool.h>
#include <stdint.h>

#include "rtp_parse.h"

#define JB_SIZE          16384u /* samples, power of two */
#define JB_MASK          (JB_SIZE - 1u)
#define JB_MAX_AHEAD     (JB_SIZE / 2u) /* furthest writable position */
#define JB_HISTORY       (JB_SIZE - JB_MAX_AHEAD - 1u) /* played samples still readable */
#define JB_MAX_PACKET    2880u          /* 60 ms at 48 kHz, longest Opus frame */
#define JB_MAX_L16       240u           /* 5 ms */
#define JB_GUARD         2u  /* cells the DMA may be fetching right now */
#define JB_PIPELINE      1u  /* DAC holding register, in samples */
#define JB_OUT_DELAY     2u  /* position fetched next -> output: rest of the current
                                period, then the holding register */
#define JB_RAMP          32u /* fade-in length after a gap, in samples */
#define JB_LATENCY_MAX   4800u /* 100 ms */
#define JB_SILENCE       0x8000u /* offset binary mid-scale */

typedef enum {
    JB_RESYNC_NONE = 0,
    JB_RESYNC_START,   /* first packet of a stream */
    JB_RESYNC_SSRC,    /* sender restarted */
    JB_RESYNC_TS_JUMP, /* timestamp far outside of the window */
    JB_RESYNC_LATE,    /* packets keep arriving too late */
    JB_RESYNC_LEVEL,   /* filtered margin out of range */
    JB_RESYNC_USER,    /* configuration changed */
    JB_RESYNC_MEDIA,   /* alignment on the media clock */
} jb_resync_t;

/*
 * Media clock shared with the sender (PTP): 'now' as an RTP timestamp. When it is
 * available and the timestamps agree with it, a sample leaves the DAC exactly
 * 'latency' after its timestamp. Otherwise the clock is recovered from the arrival
 * of the packets.
 */
typedef struct {
    uint32_t ts;
    float    frac;
} jb_media_t;

typedef struct {
    uint32_t packets;
    uint32_t malformed;
    uint32_t lost;        /* from sequence numbers */
    uint32_t reordered;   /* late or duplicated sequence numbers */
    uint32_t late;        /* packets dropped, already played */
    uint32_t samples;     /* samples written in the ring */
    uint32_t concealed;   /* synthetic samples really played */
    uint32_t gaps;        /* number of concealment bursts played */
    uint32_t resyncs;
    uint32_t underruns;   /* control tick ran too late */
} jb_stats_t;

/* Large arrays, kept out of jb_t so that the rest can stay in the fastest memory */
typedef struct {
    int16_t pcm[JB_SIZE];  /* samples as received, so that cells can be finalized
                              again when a late packet shows up */
    uint8_t cell[JB_SIZE]; /* cell state, see jitter_buffer.c */
} jb_store_t;

typedef struct {
    /* --- configuration --- */
    uint32_t fs_hz;
    uint32_t period_nom;  /* timer ticks per sample */
    uint32_t period_base; /* same, Q16, corrected by the clock calibration */
    uint32_t tick;        /* samples between two jb_tick() calls */
    uint32_t latency;     /* target packetization + buffering, samples */
    uint32_t margin_min;  /* lowest acceptable arrival margin, samples */
    int32_t  gain_q15;

    /* --- ring --- */
    uint16_t *ring;          /* finalized, offset binary, read by the DMA */
    int16_t  *pcm;           /* jb_store_t */
    uint8_t  *cell;
    uint32_t  walk;          /* next position to finalize */
    uint32_t  released;      /* next position to release after playback */
    uint32_t  filled;        /* end of the furthest samples written */
    int32_t   last;          /* last finalized value */
    int32_t   fade;          /* decaying value a fade-in starts from */
    uint32_t  ramp;          /* remaining fade-in samples */
    bool      last_released_fill;
    bool      primed;        /* real audio played since the stream start */

    /* --- stream --- */
    bool        active;
    jb_resync_t resync_req;
    jb_resync_t resync_last;
    uint32_t    ssrc;
    uint32_t    ts_offset;
    uint16_t    seq_next;
    uint32_t    ts_next;     /* end of the last packet in order */
    uint8_t     payload_type;
    uint32_t    packet_len;  /* samples */
    uint32_t    decode_len;  /* time kept to decode a packet, samples */
    uint32_t    last_rx;     /* read position at the last packet */
    uint32_t    last_write;  /* write position of the last packet */
    uint32_t    late_since;
    bool        late_run;

    /* --- clock recovery --- */
    float    target;    /* wanted margin, samples */
    float    margin;    /* last measured margin, samples */
    float    margin_f;  /* low-pass filtered margin */
    float    margin_lo; /* extrema since the last snapshot */
    float    margin_hi;
    float    jitter;    /* RFC 3550 estimator, samples */
    float    integ;     /* ppm */
    float    ppm;       /* > 0: play faster */
    bool     on_media;  /* locked on the media clock */
    bool     media_seen;
    int32_t  media_lead; /* margin the packets would have on the media clock */
    uint32_t media_since; /* position since when they agree with it */
    bool     media_agree;
    float    phase_f;   /* filtered lateness on the media clock, samples */
    uint32_t locked_for;         /* samples since the last resync */
    int32_t  corr_q32;           /* ppm as a fraction, Q32 */
    uint32_t period_q16;         /* wanted sample period, ticks Q16 */
    uint32_t sd_acc;             /* sigma-delta remainder, Q16 */

    /* --- test tone --- */
    uint32_t tone_inc;
    uint32_t tone_phase;
    int16_t  sine[257];

    jb_stats_t stats;
} jb_t;

typedef struct {
    jb_stats_t  stats;
    bool        active;
    bool        tone;
    jb_resync_t resync_last;
    uint32_t    ssrc;
    uint8_t     payload_type;
    uint32_t    packet_len;
    uint32_t    decode_len;
    uint32_t    latency_cfg;
    uint32_t    margin_min;
    float       latency; /* current packetization + margin + DAC, samples */
    float       target;
    float       margin_f;
    float       margin_lo;
    float       margin_hi;
    float       jitter;
    float       ppm;
    bool        on_media;
    bool        media_seen; /* media clock available */
    int32_t     media_lead; /* margin on the media clock once decoded, samples; < 4: too late */
    float       phase;      /* error on the media clock, samples, > 0: late */
    bool        tracking; /* false during fast acquisition */
} jb_snapshot_t;

void jb_init(jb_t *jb, uint16_t *ring, jb_store_t *store, uint32_t fs_hz, uint32_t period_nom,
             uint32_t tick_samples);

/*
 * Store one L16 packet. rd is the position the DMA fetches next, frac the elapsed
 * part [0..1[ of the current sample period. media: media clock at the same time,
 * or NULL.
 */
void jb_rx(jb_t *jb, const rtp_packet_t *pkt, uint32_t rd, float frac, const jb_media_t *media);

/*
 * The same in two steps, for a codec. jb_arrival() does all that depends on the
 * arrival time of a packet of n samples: statistics, clock recovery, alignment.
 * decode_len is the time it may take to decode, in samples. Returns false if the
 * packet is useless. jb_write() stores its samples once decoded, in one or several
 * calls; synthetic ones count as concealed. It returns false if all of them were too
 * late or already there.
 */
bool jb_arrival(jb_t *jb, const rtp_packet_t *pkt, uint32_t n, uint32_t decode_len, uint32_t rd,
                float frac, const jb_media_t *media, bool *in_order);
bool jb_write(jb_t *jb, uint32_t ts, const int16_t *pcm, uint32_t n, bool synthetic, uint32_t rd);

/* A packet counted as lost has been found: it was only reordered */
void jb_found(jb_t *jb);

/* Samples left before 'ts' is fetched by the DMA; negative: played */
static inline int32_t jb_time_left(const jb_t *jb, uint32_t ts, uint32_t rd)
{
    return (int32_t)(ts - jb->ts_offset - rd);
}

/* Forget the stream: the next packet starts a new one */
void jb_stop(jb_t *jb);

/* Align the stream again on its next packet, e.g. for a new media clock offset */
void jb_realign(jb_t *jb);

/*
 * Control tick: releases played cells and finalizes the ones about to be
 * played. Integer only, safe in an interrupt. Returns true when the stream
 * has just timed out.
 */
bool jb_tick(jb_t *jb, uint32_t rd);

/*
 * Played samples stay in the ring: copy those from *pos up to rd (excluded),
 * as sent to the DAC. Only the last JB_HISTORY ones are guaranteed, so *pos is
 * moved forward when it is older. Needs no serialization.
 */
uint32_t jb_history(const jb_t *jb, uint32_t rd, uint32_t *pos, int16_t *out, uint8_t *concealed,
                    uint32_t max);

/* Next sample period in timer ticks (first order sigma-delta). */
static inline uint32_t jb_next_period(jb_t *jb)
{
    uint32_t acc = jb->sd_acc + jb->period_q16;
    jb->sd_acc = acc & 0xFFFFu;
    return acc >> 16;
}

/*
 * Sample period for 0 ppm in timer ticks Q16, from a measurement of the timer
 * clock. Integer only, safe in an interrupt.
 */
void jb_set_period(jb_t *jb, uint32_t period_q16);
void jb_set_latency(jb_t *jb, uint32_t latency, uint32_t margin_min);
void jb_set_tone(jb_t *jb, uint32_t freq_hz); /* 0: off */
void jb_snapshot(jb_t *jb, jb_snapshot_t *out, bool reset_extrema);
void jb_reset_stats(jb_t *jb);
const char *jb_resync_name(jb_resync_t reason);

#endif
