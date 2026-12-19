#include "jitter_buffer.h"

#include <math.h>
#include <string.h>

#ifdef __arm__
#define JB_HOT __attribute__((section(".itcm_text")))
#else
#define JB_HOT
#endif

/*
 * Cell state: bits 1..0 = kind, bits 7..2 = fade-in samples left after this
 * cell. The latter allows a late packet to resume a fade already in progress.
 * Synthetic samples come from a decoder that hides a loss: they are played as real
 * ones, but counted as concealed.
 */
#define CELL_EMPTY 0u
#define CELL_REAL  1u
#define CELL_FILL  2u /* concealment */
#define CELL_SYNTH 3u /* synthetic samples */
#define CELL_KIND(c) ((c) & 3u)
#define RAMP_SYNTH 63u /* instead of the count, to recognize them after playback */

static inline uint32_t cell_ramp(uint32_t c)
{
    return c >> 2 == RAMP_SYNTH ? 0u : c >> 2;
}

#define HORIZON_EXTRA   4u    /* finalized cells beyond the next tick */
#define TIMEOUT_MS      100u  /* silence after which the stream is stopped, */
#define TIMEOUT_PACKETS 4u    /* at least this number of packets */
#define LATE_RESYNC_MS  10u   /* sustained lateness before a resync */
#define LEVEL_ERR_MAX   64.0f /* samples, or half of the target if it is more */
#define MARGIN_FLOOR    2.0f  /* samples */
#define MEDIA_ERR_MAX   8.0f  /* samples: beyond, jump instead of sliding */
#define MEDIA_AGREE_S   2u    /* before leaving the adaptive mode */

/*
 * Loop gains. Plant: d(margin)/dt = -0.048 samples/s per ppm at 48 kHz.
 * Both sets are critically damped (zeta = 1), well under the corner of the
 * measurement filter.
 */
#define FILTER_TAU_S    0.25f
#define ACQ_TIME_S      8u
#define KP_ACQ          40.0f /* ppm / sample */
#define KI_ACQ          19.2f /* ppm / sample / s */
#define KP_TRACK        10.0f
#define KI_TRACK        1.2f
#define PPM_MAX         300.0f

static float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline int32_t ring_get(const jb_t *jb, uint32_t pos)
{
    return (int32_t)jb->ring[pos & JB_MASK] - (int32_t)JB_SILENCE;
}

static inline void ring_put(jb_t *jb, uint32_t pos, int32_t v)
{
    jb->ring[pos & JB_MASK] = (uint16_t)(v + (int32_t)JB_SILENCE);
}

JB_HOT static void update_period(jb_t *jb)
{
    int64_t delta = ((int64_t)jb->period_base * jb->corr_q32) >> 32;
    jb->period_q16 = (uint32_t)((int64_t)jb->period_base - delta);
}

static void set_ppm(jb_t *jb, float ppm)
{
    jb->ppm = ppm;
    jb->corr_q32 = (int32_t)(ppm * 4294.967296f);
    update_period(jb);
}

static void update_target(jb_t *jb)
{
    int32_t t   = (int32_t)jb->latency - (int32_t)(jb->packet_len + JB_PIPELINE);
    int32_t min = (int32_t)(jb->margin_min + jb->decode_len);
    if (t < min) {
        t = min;
    }
    jb->target = (float)t;
}

JB_HOT static int32_t tone_sample(jb_t *jb)
{
    uint32_t i = jb->tone_phase >> 24;
    int32_t  f = (int32_t)((jb->tone_phase >> 8) & 0xFFFFu);
    int32_t  a = jb->sine[i];
    int32_t  b = jb->sine[i + 1u];
    jb->tone_phase += jb->tone_inc;
    return ((a + (((b - a) * f) >> 16)) * jb->gain_q15) >> 15;
}

/*
 * Finalize cells up to 'end' (excluded): real samples are kept (and blended in
 * after a gap), missing ones become an exponential decay to mid-scale.
 */
JB_HOT static void finalize(jb_t *jb, uint32_t end)
{
    while ((int32_t)(end - jb->walk) > 0) {
        uint32_t pos = jb->walk++;
        uint8_t *cell = &jb->cell[pos & JB_MASK];

        if (jb->tone_inc != 0u) {
            jb->last = tone_sample(jb);
            ring_put(jb, pos, jb->last);
            jb->ramp = 0;
            *cell = CELL_REAL;
        } else if (CELL_KIND(*cell) == CELL_REAL || CELL_KIND(*cell) == CELL_SYNTH) {
            int32_t v = jb->pcm[pos & JB_MASK];
            if (jb->ramp != 0u) {
                jb->fade = (jb->fade * 15) / 16;
                v = jb->fade + ((v - jb->fade) * (int32_t)(JB_RAMP + 1u - jb->ramp)) /
                               (int32_t)(JB_RAMP + 1u);
                jb->ramp--;
            }
            ring_put(jb, pos, v);
            jb->last = v;
            *cell = (uint8_t)(CELL_KIND(*cell) == CELL_REAL ? CELL_REAL | (jb->ramp << 2)
                                                            : CELL_SYNTH | (RAMP_SYNTH << 2));
        } else {
            jb->last = (jb->last * 15) / 16;
            jb->fade = jb->last;
            jb->ramp = JB_RAMP;
            ring_put(jb, pos, jb->last);
            *cell = (uint8_t)(CELL_FILL | (JB_RAMP << 2));
        }
    }
}

/* Finalize again from 'pos' because its content changed. */
static void rewind_to(jb_t *jb, uint32_t pos)
{
    uint32_t end = jb->walk;
    if ((int32_t)(end - pos) <= 0) {
        return;
    }
    jb->walk = pos;
    jb->last = ring_get(jb, pos - 1u);
    jb->fade = jb->last;
    jb->ramp = cell_ramp(jb->cell[(pos - 1u) & JB_MASK]);
    finalize(jb, end);
}

JB_HOT static void release_played(jb_t *jb, uint32_t rd)
{
    for (; (int32_t)(rd - jb->released) > 0; jb->released++) {
        uint8_t *cell = &jb->cell[jb->released & JB_MASK];
        bool fill = CELL_KIND(*cell) != CELL_REAL;
        if (!fill) {
            jb->primed = true;
        } else if (jb->active && jb->primed) {
            jb->stats.concealed++;
            if (!jb->last_released_fill) {
                jb->stats.gaps++;
            }
        }
        jb->last_released_fill = fill;
        /* Keep the fade-in count: rewind_to() may look at the cell before. */
        *cell = (uint8_t)(*cell & ~3u);
    }
}

/*
 * How late we are on the media clock, in samples: position p leaves the DAC in
 * (p - rd) + JB_OUT_DELAY - frac, and should in (its timestamp - now) + latency.
 */
static float media_phase(const jb_t *jb, const jb_media_t *m, uint32_t rd, float frac)
{
    int32_t whole = (int32_t)(m->ts - jb->ts_offset - rd + JB_OUT_DELAY - jb->latency);
    return (float)whole + m->frac - frac;
}

/* Offset that cancels this phase, to half a sample. Returns the margin of 'ts'. */
static int32_t media_offset(const jb_t *jb, const jb_media_t *m, uint32_t ts, uint32_t rd,
                            float frac, uint32_t *offset)
{
    float part = m->frac - frac;
    *offset = m->ts - rd + JB_OUT_DELAY - jb->latency + (part > 0.5f) - (part < -0.5f);
    return (int32_t)(ts - *offset - rd);
}

/* Can a packet with this margin be played? */
static bool media_fits(const jb_t *jb, int32_t lead)
{
    return lead >= (int32_t)(JB_GUARD + 2u + jb->decode_len) && lead + (int32_t)jb->packet_len <= (int32_t)JB_MAX_AHEAD;
}

/*
 * Map 'ts' on the media clock when there is one and the packet can be played in
 * time, otherwise so that it plays 'target' samples from now.
 */
static void resync(jb_t *jb, jb_resync_t reason, uint32_t ts, uint32_t rd, float frac,
                   const jb_media_t *media)
{
    uint32_t offset = 0;
    update_target(jb);
    jb->on_media    = false;
    jb->media_agree = false;
    if (media != NULL) {
        jb->media_lead = media_offset(jb, media, ts, rd, frac, &offset);
        jb->on_media   = media_fits(jb, jb->media_lead);
    }
    if (!jb->on_media) {
        offset = ts - (rd + (uint32_t)jb->target);
    }
    float margin = (float)(int32_t)(ts - offset - rd);
    release_played(jb, rd);

    /* Only what has been written, or finalized: the rest is empty already */
    uint32_t end = (int32_t)(jb->filled - jb->walk) > 0 ? jb->filled : jb->walk;
    for (uint32_t pos = rd + JB_GUARD; (int32_t)(end - pos) > 0; pos++) {
        jb->cell[pos & JB_MASK] = CELL_EMPTY;
    }
    jb->filled = rd;
    rewind_to(jb, rd + JB_GUARD);

    jb->ts_offset  = offset;
    jb->margin_f   = margin;
    jb->margin     = margin;
    jb->margin_lo  = margin;
    jb->margin_hi  = margin;
    jb->last_write = ts - offset;
    jb->phase_f    = jb->on_media ? media_phase(jb, media, rd, frac) : 0.0f;
    jb->locked_for = 0;
    jb->late_run   = false;
    jb->resync_req = JB_RESYNC_NONE;
    jb->resync_last = reason;
    if (reason == JB_RESYNC_START) {
        jb->primed = false; /* the initial silence is not concealment */
    } else {
        jb->stats.resyncs++;
    }
    /*
     * The integrator is kept on purpose: it holds the frequency offset of the
     * crystals, which a resync does not change.
     */
}

/* Choose between the two clocks before a packet is placed. May request a resync. */
static void select_clock(jb_t *jb, uint32_t ts, uint32_t rd, float frac, const jb_media_t *media)
{
    jb->media_seen = media != NULL;
    if (media == NULL) {
        if (jb->on_media) { /* go on from here, without any jump */
            jb->on_media = false;
            jb->target   = jb->margin_f;
        }
        jb->media_agree = false;
        return;
    }
    if (jb->on_media) {
        if (fabsf(media_phase(jb, media, rd, frac)) > MEDIA_ERR_MAX) {
            jb->resync_req = JB_RESYNC_MEDIA; /* the time has been set */
        }
        return;
    }
    uint32_t offset;
    jb->media_lead = media_offset(jb, media, ts, rd, frac, &offset);
    if (!media_fits(jb, jb->media_lead)) {
        jb->media_agree = false;
    } else if (!jb->media_agree) {
        jb->media_agree = true;
        jb->media_since = rd;
    } else if (rd - jb->media_since >= MEDIA_AGREE_S * jb->fs_hz) {
        float phase = media_phase(jb, media, rd, frac);
        if (fabsf(phase) > MEDIA_ERR_MAX) {
            jb->resync_req = JB_RESYNC_MEDIA;
        } else {
            jb->on_media = true;
            jb->phase_f  = phase;
        }
    }
}

static void clock_recovery(jb_t *jb, float margin, const float *phase, uint32_t elapsed)
{
    float fs = (float)jb->fs_hz;
    float dt = clampf((float)elapsed / fs, 0.0f, 0.1f);

    float d = fabsf(margin - jb->margin);
    jb->jitter += (d - jb->jitter) * (1.0f / 16.0f);
    jb->margin = margin;
    jb->margin_lo = fminf(jb->margin_lo, margin);
    jb->margin_hi = fmaxf(jb->margin_hi, margin);

    jb->margin_f += (margin - jb->margin_f) * (dt / (FILTER_TAU_S + dt));
    if (phase != NULL) {
        jb->phase_f += (*phase - jb->phase_f) * (dt / (FILTER_TAU_S + dt));
    }

    /* The media clock is free of network jitter: the fast loop can stay */
    bool  acq = jb->locked_for < ACQ_TIME_S * jb->fs_hz;
    bool  fast = acq || phase != NULL;
    float kp  = fast ? KP_ACQ : KP_TRACK;
    float ki  = fast ? KI_ACQ : KI_TRACK;
    if (acq) {
        jb->locked_for += elapsed;
    }

    /* Packets arriving earlier and earlier: the sender is faster than us. */
    float err = phase != NULL ? jb->phase_f : jb->margin_f - jb->target;
    jb->integ = clampf(jb->integ + ki * err * dt, -PPM_MAX, PPM_MAX);
    set_ppm(jb, clampf(kp * err + jb->integ, -PPM_MAX, PPM_MAX));
}

void jb_init(jb_t *jb, uint16_t *ring, jb_store_t *store, uint32_t fs_hz, uint32_t period_nom,
             uint32_t tick_samples)
{
    memset(jb, 0, sizeof(*jb));
    memset(store, 0, sizeof(*store));
    jb->ring       = ring;
    jb->pcm        = store->pcm;
    jb->cell       = store->cell;
    jb->fs_hz      = fs_hz;
    jb->period_nom = period_nom;
    jb->period_base = period_nom << 16;
    jb->tick       = tick_samples;
    jb->latency    = fs_hz / 1000u;
    jb->margin_min = tick_samples;
    jb->gain_q15   = 32767;
    jb->walk       = 1; /* cell 0 is fetched as soon as the DMA starts */
    for (uint32_t i = 0; i < JB_SIZE; i++) {
        ring[i] = JB_SILENCE;
    }
    for (uint32_t i = 0; i < 257u; i++) {
        jb->sine[i] = (int16_t)lrintf(32767.0f * sinf((float)i * 6.2831853f / 256.0f));
    }
    set_ppm(jb, 0.0f);
    finalize(jb, 2u * tick_samples + HORIZON_EXTRA);
}

bool jb_arrival(jb_t *jb, const rtp_packet_t *pkt, uint32_t n, uint32_t decode_len, uint32_t rd,
                float frac, const jb_media_t *media, bool *in_order)
{
    if (n == 0u || n > JB_MAX_PACKET) {
        jb->stats.malformed++;
        return false;
    }
    jb->stats.packets++;
    if (jb->tone_inc != 0u) {
        return false;
    }

    /* Sequence tracking (statistics only, placement relies on timestamps) */
    *in_order = true;
    if (!jb->active || pkt->ssrc != jb->ssrc) {
        jb->resync_req = jb->active ? JB_RESYNC_SSRC : JB_RESYNC_START;
        jb->ssrc       = pkt->ssrc;
        jb->seq_next   = (uint16_t)(pkt->seq + 1u);
        jb->jitter     = 0.0f;
    } else {
        int16_t delta = (int16_t)(pkt->seq - jb->seq_next);
        if (delta == 0 && !jb->on_media && (int32_t)(pkt->timestamp - jb->ts_next) < 0 &&
            jb->resync_req == JB_RESYNC_NONE) {
            /*
             * The sender moved its timestamps back. Those of Opus often do after the first
             * packet, by the delay of the encoder: the margin would be too short from now on.
             */
            jb->resync_req = JB_RESYNC_TS_JUMP;
        }
        if (delta >= 0) {
            jb->stats.lost += (uint32_t)delta;
            jb->seq_next = (uint16_t)(pkt->seq + 1u);
        } else {
            *in_order = false;
            jb->stats.reordered++;
        }
    }
    jb->active       = true;
    jb->last_rx      = rd;
    jb->payload_type = pkt->payload_type;
    if (n != jb->packet_len || decode_len != jb->decode_len) {
        jb->packet_len = n;
        jb->decode_len = decode_len;
        if (jb->resync_req == JB_RESYNC_NONE) {
            jb->resync_req = JB_RESYNC_USER;
        }
    }

    select_clock(jb, pkt->timestamp, rd, frac, media);
    if (jb->resync_req != JB_RESYNC_NONE) {
        /* A margin out of range on the media clock: leave it for now */
        resync(jb, jb->resync_req, pkt->timestamp, rd, frac,
               jb->resync_req == JB_RESYNC_LEVEL ? NULL : media);
    }

    uint32_t pos   = pkt->timestamp - jb->ts_offset;
    int32_t  ahead = (int32_t)(pos - rd);

    if (ahead + (int32_t)n > (int32_t)JB_MAX_AHEAD || ahead < -(int32_t)jb->fs_hz) {
        resync(jb, JB_RESYNC_TS_JUMP, pkt->timestamp, rd, frac, media);
    } else if (ahead + (int32_t)n <= (int32_t)JB_GUARD) {
        /*
         * Entirely late. After a network stall the end of the burst is often
         * on time again, so only a sustained lateness moves the time base.
         */
        jb->stats.late++;
        if (!jb->late_run) {
            jb->late_run   = true;
            jb->late_since = rd;
            return false;
        }
        if (rd - jb->late_since < jb->fs_hz * LATE_RESYNC_MS / 1000u) {
            return false;
        }
        resync(jb, JB_RESYNC_LATE, pkt->timestamp, rd, frac, media);
    }
    jb->late_run = false;

    if (*in_order) {
        jb->ts_next = pkt->timestamp + n;
        pos         = pkt->timestamp - jb->ts_offset;
        ahead       = (int32_t)(pos - rd);
        float phase = jb->on_media ? media_phase(jb, media, rd, frac) : 0.0f;
        clock_recovery(jb, (float)ahead - frac, jb->on_media ? &phase : NULL, pos - jb->last_write);
        jb->last_write = pos;
        /* On the media clock, the margin is what the network makes it */
        float err_max = fmaxf(LEVEL_ERR_MAX, 0.5f * jb->target);
        if ((!jb->on_media && fabsf(jb->margin_f - jb->target) > err_max) ||
            jb->margin_f < MARGIN_FLOOR + (float)jb->decode_len) {
            jb->resync_req = JB_RESYNC_LEVEL; /* applied on the next packet */
        }
    }
    return true;
}

/* Samples come from one of the two pointers: 16-bit values, or L16 (big-endian) */
static inline bool store(jb_t *jb, uint32_t ts, const int16_t *pcm, const uint8_t *be, uint32_t n,
                         uint32_t kind, uint32_t rd)
{
    uint32_t pos   = ts - jb->ts_offset;
    int32_t  ahead = (int32_t)(pos - rd);
    if (ahead + (int32_t)n <= (int32_t)JB_GUARD || ahead + (int32_t)n > (int32_t)JB_MAX_AHEAD) {
        return false;
    }
    uint32_t i = ahead < (int32_t)JB_GUARD ? (uint32_t)((int32_t)JB_GUARD - ahead) : 0u;
    uint32_t first = pos + i;
    bool written = false;
    for (; i < n; i++) {
        uint32_t at = pos + i;
        uint8_t *cell = &jb->cell[at & JB_MASK];
        if (CELL_KIND(*cell) == CELL_REAL || CELL_KIND(*cell) == CELL_SYNTH) {
            continue; /* duplicate */
        }
        int32_t v = be != NULL ? (int16_t)(uint16_t)(((uint32_t)be[2u * i] << 8) | be[2u * i + 1u])
                               : pcm[i];
        jb->pcm[at & JB_MASK] = (int16_t)((v * jb->gain_q15) >> 15);
        *cell = (uint8_t)kind;
        jb->stats.samples += kind == CELL_REAL;
        written = true;
    }
    if (written) {
        if ((int32_t)(pos + n - jb->filled) > 0) {
            jb->filled = pos + n;
        }
        rewind_to(jb, first);
    }
    return written;
}

void jb_rx(jb_t *jb, const rtp_packet_t *pkt, uint32_t rd, float frac, const jb_media_t *media)
{
    uint32_t n = pkt->payload_len / 2u;
    bool in_order;
    if (!jb_arrival(jb, pkt, n <= JB_MAX_L16 ? n : 0u, 0, rd, frac, media, &in_order)) {
        return;
    }
    if (store(jb, pkt->timestamp, NULL, pkt->payload, n, CELL_REAL, rd) && !in_order) {
        jb_found(jb);
    }
}

bool jb_write(jb_t *jb, uint32_t ts, const int16_t *pcm, uint32_t n, bool synthetic, uint32_t rd)
{
    return jb->active && jb->tone_inc == 0u &&
           store(jb, ts, pcm, NULL, n, synthetic ? CELL_SYNTH : CELL_REAL, rd);
}

void jb_found(jb_t *jb)
{
    if (jb->stats.lost != 0u) {
        jb->stats.lost--;
    }
}

void jb_stop(jb_t *jb)
{
    jb->active = false;
}

JB_HOT bool jb_tick(jb_t *jb, uint32_t rd)
{
    bool timed_out = false;

    release_played(jb, rd);
    if ((int32_t)(jb->walk - rd) < 1) {
        jb->stats.underruns++;
        jb->walk = rd + 1u;
    }
    finalize(jb, rd + jb->tick + HORIZON_EXTRA);

    if ((int32_t)(jb->filled - rd) < 0) {
        jb->filled = rd; /* never too old to be compared */
    }
    uint32_t timeout = jb->fs_hz * TIMEOUT_MS / 1000u;
    if (timeout < TIMEOUT_PACKETS * jb->packet_len) {
        timeout = TIMEOUT_PACKETS * jb->packet_len;
    }
    if (jb->active && rd - jb->last_rx > timeout) {
        jb->active = false;
        timed_out  = true;
    }
    return timed_out;
}

JB_HOT void jb_set_period(jb_t *jb, uint32_t period_q16)
{
    jb->period_base = period_q16;
    update_period(jb);
}

void jb_set_latency(jb_t *jb, uint32_t latency, uint32_t margin_min)
{
    jb->latency    = latency > JB_LATENCY_MAX ? JB_LATENCY_MAX : latency;
    jb->margin_min = margin_min > JB_LATENCY_MAX / 2u ? JB_LATENCY_MAX / 2u : margin_min;
    if (jb->margin_min < JB_GUARD + 2u) {
        jb->margin_min = JB_GUARD + 2u;
    }
    jb_realign(jb);
}

void jb_realign(jb_t *jb)
{
    if (jb->active) {
        jb->resync_req = JB_RESYNC_USER;
    }
}

void jb_set_tone(jb_t *jb, uint32_t freq_hz)
{
    jb->active     = false;
    jb->tone_phase = 0;
    jb->tone_inc   = (uint32_t)(((uint64_t)freq_hz << 32) / jb->fs_hz);
}

uint32_t jb_history(const jb_t *jb, uint32_t rd, uint32_t *pos, int16_t *out, uint8_t *concealed,
                    uint32_t max)
{
    if (rd - *pos > JB_HISTORY) {
        *pos = rd - JB_HISTORY;
    }
    uint32_t n = 0;
    for (; n < max && *pos != rd; n++, (*pos)++) {
        out[n] = (int16_t)ring_get(jb, *pos);
        /* The kind is cleared after playback, but only these cells hold such a ramp */
        uint32_t ramp = (uint32_t)jb->cell[*pos & JB_MASK] >> 2;
        concealed[n] = ramp == JB_RAMP || ramp == RAMP_SYNTH;
    }
    return n;
}

void jb_snapshot(jb_t *jb, jb_snapshot_t *out, bool reset_extrema)
{
    out->stats        = jb->stats;
    out->active       = jb->active;
    out->tone         = jb->tone_inc != 0u;
    out->resync_last  = jb->resync_last;
    out->ssrc         = jb->ssrc;
    out->payload_type = jb->payload_type;
    out->packet_len   = jb->packet_len;
    out->decode_len   = jb->decode_len;
    out->latency_cfg  = jb->latency;
    out->margin_min   = jb->margin_min;
    out->on_media     = jb->active && jb->on_media;
    out->media_seen   = jb->media_seen;
    out->media_lead   = jb->media_lead - (int32_t)jb->decode_len;
    out->phase        = jb->phase_f;
    out->latency      = out->on_media ? (float)jb->latency + jb->phase_f
                                      : jb->margin_f + (float)(jb->packet_len + JB_PIPELINE);
    out->target       = jb->target;
    out->margin_f     = jb->margin_f;
    out->margin_lo    = jb->margin_lo;
    out->margin_hi    = jb->margin_hi;
    out->jitter       = jb->jitter;
    out->ppm          = jb->ppm;
    out->tracking     = jb->active && jb->locked_for >= ACQ_TIME_S * jb->fs_hz;
    if (reset_extrema) {
        jb->margin_lo = jb->margin;
        jb->margin_hi = jb->margin;
    }
}

void jb_reset_stats(jb_t *jb)
{
    memset(&jb->stats, 0, sizeof(jb->stats));
    jb->margin_lo = jb->margin;
    jb->margin_hi = jb->margin;
}

const char *jb_resync_name(jb_resync_t reason)
{
    static const char *const names[] = {
        "none", "start", "ssrc", "ts-jump", "late", "level", "config", "media",
    };
    return (unsigned)reason < sizeof(names) / sizeof(names[0]) ? names[reason] : "?";
}
