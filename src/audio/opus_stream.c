#include "opus_stream.h"

#include <string.h>

#include "opus.h"

#define FS        48000
#define SHORTEST  120u /* samples: the decoder only hides multiples of 2.5 ms */

static OpusDecoder *decoder(opus_stream_t *s)
{
    return (OpusDecoder *)(void *)s->decoder;
}

bool opus_stream_init(opus_stream_t *s)
{
    memset(s, 0, sizeof(*s));
    return opus_decoder_get_size(1) <= (int)sizeof(s->decoder) &&
           opus_decoder_init(decoder(s), FS, 1) == OPUS_OK;
}

uint32_t opus_stream_samples(const uint8_t *data, uint32_t len)
{
    if (len == 0u || len > OPUS_SLOT_SIZE) {
        return 0;
    }
    int n = opus_packet_get_nb_samples(data, (opus_int32)len, FS);
    return n > 0 && (uint32_t)n <= OPUS_MAX_SAMPLES ? (uint32_t)n : 0u;
}

uint32_t opus_stream_time(uint32_t samples, uint32_t cpu_mhz)
{
    /*
     * Worst times at 480 MHz, for two channels: 1.7 ms to hide 2.5 ms, 6.4 ms to decode
     * 60 ms of stereo at 256 kbit/s. Plus about 10 %.
     */
    return (82u + samples * 90u / 1000u) * 480u / cpu_mhz;
}

void opus_stream_restart(opus_stream_t *s)
{
    s->epoch++;
}

bool opus_stream_push(opus_stream_t *s, const rtp_packet_t *pkt, uint32_t samples, bool in_order)
{
    for (uint32_t i = 0; i < OPUS_SLOTS; i++) {
        opus_slot_t *p = &s->slot[i];
        if (p->used) {
            continue;
        }
        /* By words: the source is not cacheable, and newlib-nano copies bytes */
        for (uint32_t at = 0; at < pkt->payload_len; at += 4u) {
            uint32_t left = pkt->payload_len - at, w = 0;
            if (left >= 4u) {
                memcpy(&w, pkt->payload + at, 4);
            } else {
                memcpy(&w, pkt->payload + at, left);
            }
            memcpy(&p->data[at], &w, 4);
        }
        p->len      = (uint16_t)pkt->payload_len;
        p->samples  = (uint16_t)samples;
        p->seq      = pkt->seq;
        p->ts       = pkt->timestamp;
        p->in_order = in_order;
        p->epoch    = s->epoch;
        __atomic_signal_fence(__ATOMIC_RELEASE);
        p->used = true;
        return true;
    }
    s->stats.overflow++;
    return false;
}

/* Oldest packet of the current stream. Drops those that are no longer useful. */
static opus_slot_t *oldest(opus_stream_t *s)
{
    opus_slot_t *best = NULL;
    for (uint32_t i = 0; i < OPUS_SLOTS; i++) {
        opus_slot_t *p = &s->slot[i];
        if (!p->used) {
            continue;
        }
        if (p->epoch != s->cur_epoch) {
            /* Not a newer stream that has just started: that one is for the next call */
            if (p->epoch != s->epoch) {
                p->used = false;
            }
        } else if (s->synced && (int32_t)(p->ts + p->samples - s->next) <= 0) {
            s->stats.too_late++;
            p->used = false;
        } else if (best == NULL || (int32_t)(p->ts - best->ts) < 0) {
            best = p;
        }
    }
    return best;
}

/* Replace n samples, from the redundancy of the next packet when it follows */
static opus_step_t hide(opus_stream_t *s, const opus_slot_t *next, uint32_t n, opus_out_t *out)
{
    bool fec = next != NULL && next->ts == s->next + n &&
               next->seq == (uint16_t)(s->last_seq + 2u) &&
               opus_packet_has_lbrr(next->data, next->len) > 0;
    int got = opus_decode(decoder(s), fec ? next->data : NULL, fec ? next->len : 0, s->pcm, (int)n,
                          fec ? 1 : 0);
    if (got != (int)n) { /* keep the time running: the jitter buffer fills the hole */
        s->stats.errors++;
        memset(s->pcm, 0, n * sizeof(s->pcm[0]));
    }
    *out = (opus_out_t){ .ts = s->next, .n = n, .synthetic = true, .in_order = true };
    s->next       += n;
    s->hidden_run += n;
    s->last_seq++;
    s->stats.hidden++;
    s->stats.fec += fec;
    return OPUS_OUT;
}

opus_step_t opus_stream_step(opus_stream_t *s, bool expired, opus_out_t *out)
{
    if (s->cur_epoch != s->epoch) {
        s->cur_epoch = s->epoch;
        s->synced    = false;
        opus_decoder_ctl(decoder(s), OPUS_RESET_STATE);
    }

    opus_slot_t *p = oldest(s);
    if (!s->synced) {
        if (p == NULL) {
            return OPUS_IDLE;
        }
        s->synced     = true;
        s->next       = p->ts;
        s->hidden_run = 0;
    }

    /*
     * A packet may overlap what precedes: some senders subtract the delay of the encoder
     * from the timestamps after the first packet. It is the next one all the same.
     */
    if (p == NULL || (int32_t)(p->ts - s->next) > 0) { /* missing */
        uint32_t gap = p != NULL ? p->ts - s->next : s->frame;
        uint32_t n   = (gap < s->frame ? gap : s->frame) / SHORTEST * SHORTEST;
        if (s->hidden_run < OPUS_HIDE_MAX && n != 0u) {
            return expired ? hide(s, p, n, out) : OPUS_WAIT;
        }
        if (p == NULL) {
            return OPUS_IDLE;
        }
        s->next = p->ts; /* long interruption: go on from here */
    }

    int got = opus_decode(decoder(s), p->data, p->len, s->pcm, OPUS_MAX_SAMPLES, 0);
    *out = (opus_out_t){ .ts = p->ts, .n = p->samples, .in_order = p->in_order };
    if (got != p->samples) {
        s->stats.errors++;
        out->synthetic = true;
        if (opus_decode(decoder(s), NULL, 0, s->pcm, p->samples, 0) != p->samples) {
            memset(s->pcm, 0, p->samples * sizeof(s->pcm[0]));
        }
    } else {
        s->stats.decoded++;
    }
    s->next       = p->ts + p->samples;
    s->frame      = p->samples;
    s->last_seq   = p->seq;
    s->hidden_run = 0;
    p->used = false;
    return OPUS_OUT;
}
