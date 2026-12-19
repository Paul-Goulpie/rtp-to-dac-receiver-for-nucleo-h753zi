/*
 * Opus (RFC 6716, RFC 7587) decoding of one RTP stream: packets are kept until it is
 * their turn, then decoded in order; the decoder hides the missing ones.
 *
 * Portable code: no RTOS, no register access. One producer (reception) and one
 * consumer (decoding), where the producer may interrupt the consumer but not the
 * other way round.
 */
#ifndef OPUS_STREAM_H
#define OPUS_STREAM_H

#include <stdbool.h>
#include <stdint.h>

#include "rtp_parse.h"

#define OPUS_MAX_SAMPLES   2880u /* 60 ms */
#define OPUS_SLOTS         48u   /* packets waiting for a missing one: 100 ms of 2.5 ms */
#define OPUS_SLOT_SIZE     1460u /* bytes, all that fits in an Ethernet frame */
#define OPUS_DECODER_SIZE  18600u
#define OPUS_HIDE_MAX      4800u /* samples hidden in a row, then silence */

typedef struct {
    uint32_t decoded;  /* packets */
    uint32_t hidden;   /* missing packets replaced by the decoder */
    uint32_t fec;      /* among them, rebuilt from the next packet */
    uint32_t too_late; /* arrived after their replacement, or twice */
    uint32_t errors;   /* refused by the decoder */
    uint32_t overflow; /* no free slot */
} opus_stats_t;

typedef struct {
    volatile bool used;
    bool     in_order;
    uint8_t  epoch;
    uint16_t seq;
    uint16_t len;
    uint16_t samples;
    uint32_t ts;
    uint8_t  data[OPUS_SLOT_SIZE] __attribute__((aligned(4)));
} opus_slot_t;

typedef struct {
    opus_slot_t slot[OPUS_SLOTS];
    uint64_t    decoder[OPUS_DECODER_SIZE / 8u];
    int16_t     pcm[OPUS_MAX_SAMPLES];
    volatile uint8_t epoch; /* changes with each new stream */
    /* --- consumer --- */
    uint8_t  cur_epoch;
    bool     synced;        /* 'next' is valid */
    uint32_t next;          /* timestamp of the next sample to decode */
    uint32_t frame;         /* samples in the last packet */
    uint32_t hidden_run;    /* samples hidden in a row */
    uint16_t last_seq;
    opus_stats_t stats;
} opus_stream_t;

typedef enum {
    OPUS_IDLE, /* nothing to do before the next packet */
    OPUS_WAIT, /* a packet is missing, but can still arrive */
    OPUS_OUT,  /* samples decoded */
} opus_step_t;

typedef struct {
    uint32_t ts;
    uint32_t n;
    bool     synthetic;
    bool     in_order;
} opus_out_t;

/* Returns false if the library needs another OPUS_DECODER_SIZE. Clears everything. */
bool opus_stream_init(opus_stream_t *s);

/* Samples at 48 kHz in a packet, 0 if it is not valid or too long */
uint32_t opus_stream_samples(const uint8_t *data, uint32_t len);

/*
 * Time to keep for the decoder between the arrival of a packet and its playback, in
 * samples: two channels that both hide a loss at the same time.
 */
uint32_t opus_stream_time(uint32_t samples, uint32_t cpu_mhz);

/* --- producer --- */
void opus_stream_restart(opus_stream_t *s); /* the next packet starts another stream */
bool opus_stream_push(opus_stream_t *s, const rtp_packet_t *pkt, uint32_t samples, bool in_order);

/* --- consumer --- */

/*
 * Decode one packet, or hide one. 'expired': the sample at s->next cannot wait any
 * longer. Samples are in s->pcm.
 */
opus_step_t opus_stream_step(opus_stream_t *s, bool expired, opus_out_t *out);

#endif
