/*
 * Host simulation of the Opus path: a sender with its own crystal, a network with
 * jitter, loss and reordering, and a decoder as slow as on the board.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jitter_buffer.h"
#include "opus.h"
#include "opus_stream.h"

#define FS   48000.0
#define TICK 12u
#define MAXQ 1024
#define FREQ 440.0

static int failures;

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            failures++;                                   \
            printf("  FAIL %s:%d ", __FILE__, __LINE__);  \
            printf(__VA_ARGS__);                          \
            printf("\n");                                 \
        }                                                 \
    } while (0)

typedef struct {
    const char *name;
    uint32_t frame;
    int      application;
    int      bitrate;
    double   ppm, jitter_us, loss, reorder;
    double   outage_at, outage_ms;
    double   restart_at;
    uint32_t latency, margin;
    bool     fec, ptp;
    double   seconds;
    uint32_t preskip; /* subtracted from the timestamps after the first packet */
} scenario_t;

typedef struct {
    jb_snapshot_t snap;
    opus_stats_t  opus;
    double snr_db, freq, lat_ms, max_step;
    uint32_t sent, fill; /* samples that neither the stream nor the decoder provided */
    uint32_t late_concealed;
} result_t;

typedef struct {
    double   at;
    uint32_t len, ts, ssrc;
    uint16_t seq;
    uint8_t  data[OPUS_SLOT_SIZE];
} dgram_t;

static double rnd(void)
{
    return (double)rand() / ((double)RAND_MAX + 1.0);
}

/* Fit a sine of unknown frequency; returns the SNR in dB */
static double fit(const double *x, int n, double *freq)
{
    double best = -100.0;
    for (int k = -30; k <= 30; k++) {
        double f = FREQ * (1.0 + k * 1e-5), w = 2.0 * M_PI * f / FS;
        double a = 0, b = 0, e = 0;
        for (int i = 0; i < n; i++) {
            a += x[i] * cos(w * i);
            b += x[i] * sin(w * i);
        }
        a *= 2.0 / n;
        b *= 2.0 / n;
        for (int i = 0; i < n; i++) {
            double d = x[i] - a * cos(w * i) - b * sin(w * i);
            e += d * d;
        }
        double snr = 10.0 * log10((a * a + b * b) / 2.0 / (e / n + 1e-12));
        if (snr > best) {
            best = snr;
            *freq = f;
        }
    }
    return best;
}

static result_t run(const scenario_t *s)
{
    static jb_t jb;
    static uint16_t ring[JB_SIZE];
    static jb_store_t mem;
    static opus_stream_t os;
    static dgram_t q[MAXQ];
    static double tail[24000];
    result_t r = { 0 };
    uint32_t qh = 0, qt = 0, ntail = 0;

    srand(1);
    jb_init(&jb, ring, &mem, 48000, 5000, TICK);
    jb_set_latency(&jb, s->latency, s->margin);
    CHECK(opus_stream_init(&os), "decoder size");
    int err;
    OpusEncoder *enc = opus_encoder_create(48000, 1, s->application, &err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(s->bitrate));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
    if (s->fec) {
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(20));
        opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    }

    const double   fs_tx = FS * (1.0 + s->ppm * 1e-6);
    const uint32_t ts0   = 0xFFFF0000u;
    double   t = 0.0, busy = 0.0, prev = 0.0, last_at = 0.0;
    uint32_t k = 0, rd = 0, ssrc = 1, mid_concealed = 0;
    uint16_t seq = 65500;
    uint32_t pattern[2 * TICK];
    for (uint32_t i = 0; i < 2 * TICK; i++) pattern[i] = 5000;
    bool working = false, mid = false, restarted = false;
    opus_out_t job;

    while (t < s->seconds) {
        double period = pattern[rd % (2 * TICK)] / 240e6;

        while ((k + s->frame) / fs_tx <= t + period) {
            int16_t x[OPUS_MAX_SAMPLES];
            for (uint32_t i = 0; i < s->frame; i++) {
                x[i] = (int16_t)lrint(20000.0 * sin(2.0 * M_PI * FREQ * (k + i) / FS));
            }
            double sent = (k + s->frame) / fs_tx;
            if (s->restart_at > 0 && sent > s->restart_at && !restarted) {
                restarted = true;
                ssrc++;
                seq = 7;
            }
            dgram_t *d = &q[qh % MAXQ];
            d->len  = (uint32_t)opus_encode(enc, x, (int)s->frame, d->data, sizeof(d->data));
            d->ts   = ts0 + k - (k != 0 ? s->preskip : 0u);
            d->seq  = seq++;
            d->ssrc = ssrc;
            /* Some packets on their way, so that they can be swapped */
            d->at   = sent + (s->reorder > 0 ? 6e-3 : 0) + rnd() * s->jitter_us * 1e-6;
            d->at   = d->at < last_at ? last_at : d->at;
            k += s->frame;
            r.sent++;
            bool out = s->outage_at > 0 && sent > s->outage_at &&
                       sent < s->outage_at + s->outage_ms * 1e-3;
            if (rnd() < s->loss || out) {
                continue;
            }
            last_at = d->at;
            qh++;
            if (rnd() < s->reorder && qh - qt >= 2) {
                dgram_t tmp = q[(qh - 2) % MAXQ];
                double  a = tmp.at;
                q[(qh - 2) % MAXQ] = *d;
                q[(qh - 2) % MAXQ].at = a;
                tmp.at = d->at;
                *d = tmp;
            }
        }

        while (qt != qh && q[qt % MAXQ].at < t + period) {
            dgram_t *d = &q[qt++ % MAXQ];
            rtp_packet_t p = { .payload = d->data, .payload_len = d->len, .timestamp = d->ts,
                               .ssrc = d->ssrc, .seq = d->seq, .payload_type = 96 };
            uint32_t n = opus_stream_samples(d->data, d->len);
            CHECK(n == s->frame, "packet of %u samples", n);
            bool     in_order, active = jb.active;
            uint32_t resyncs = jb.stats.resyncs;
            double   now = d->at * FS;
            jb_media_t media = { ts0 + (uint32_t)floor(now), (float)(now - floor(now)) };
            double   frac = (d->at - t) / period;
            if (jb_arrival(&jb, &p, n, opus_stream_time(n, 480), rd, (float)(frac < 0 ? 0 : frac),
                           s->ptp ? &media : NULL, &in_order)) {
                if (!active || (jb.stats.resyncs != resyncs &&
                                (jb.resync_last == JB_RESYNC_SSRC ||
                                 jb.resync_last == JB_RESYNC_TS_JUMP ||
                                 jb.resync_last == JB_RESYNC_LATE))) {
                    opus_stream_restart(&os);
                }
                CHECK(opus_stream_push(&os, &p, n, in_order), "no free slot");
            }
        }

        /* The decoder: its result is available after the worst time, for a loss */
        if (working && t >= busy) {
            working = false;
            if (jb_write(&jb, job.ts, os.pcm, job.n, job.synthetic, rd) && !job.in_order) {
                jb_found(&jb);
            }
        }
        if (!working) {
            int32_t left = jb_time_left(&jb, os.next, rd) - (int32_t)opus_stream_time(os.frame, 480);
            if (opus_stream_step(&os, left <= 0, &job) == OPUS_OUT) {
                working = true;
                busy = t + (job.synthetic ? 0.95 * opus_stream_time(job.n, 480) / FS
                                          : 2 * (150e-6 + 0.036 * job.n / FS));
            }
        }

        uint32_t kind = jb.cell[rd & JB_MASK] & 3u;
        double v = ((double)ring[rd & JB_MASK] - 32768.0) / 32768.0;
        if (fabs(v - prev) > r.max_step) r.max_step = fabs(v - prev);
        prev = v;
        r.fill += jb.active && jb.primed && kind != 1u && kind != 3u;
        t += period;
        rd++;
        if (t > s->seconds - 0.5 && ntail < 24000) tail[ntail++] = v;
        if (!mid && t > s->seconds / 2) {
            mid = true;
            mid_concealed = jb.stats.concealed;
        }
        r.lat_ms = (t + 1.0 / FS - (double)(uint32_t)(rd - 1u + jb.ts_offset - ts0) / fs_tx) * 1e3;

        if (rd % TICK == 0) {
            uint32_t half = (rd / TICK + 1u) % 2u;
            jb_tick(&jb, rd);
            for (uint32_t i = 0; i < TICK; i++) {
                pattern[half * TICK + i] = jb_next_period(&jb);
            }
        }
    }
    jb_snapshot(&jb, &r.snap, false);
    opus_encoder_destroy(enc);
    r.opus = os.stats;
    r.snr_db = fit(tail, (int)ntail, &r.freq);
    r.late_concealed = r.snap.stats.concealed - mid_concealed;
    printf("%-22s lat %6.2f ms  ppm %+7.2f  snr %5.1f dB  sent %u decoded %u hidden %u (fec %u) "
           "too late %u | lost %u late %u conceal %u fill %u resync %u(%s) step %.3f\n",
           s->name, r.lat_ms, (double)r.snap.ppm, r.snr_db, r.sent, r.opus.decoded, r.opus.hidden,
           r.opus.fec, r.opus.too_late, r.snap.stats.lost, r.snap.stats.late,
           r.snap.stats.concealed, r.fill, r.snap.stats.resyncs, jb_resync_name(r.snap.resync_last),
           r.max_step);
    CHECK(r.opus.errors == 0 && r.opus.overflow == 0, "decoder errors %u, overflow %u",
          r.opus.errors, r.opus.overflow);
    return r;
}

static void test_damaged(void)
{
    static opus_stream_t os;
    CHECK(opus_stream_init(&os), "decoder size");
    uint8_t data[OPUS_SLOT_SIZE];
    uint32_t outs = 0;
    for (uint32_t i = 0; i < 20000; i++) {
        uint32_t len = (uint32_t)(rnd() * (i % 4 ? 80 : OPUS_SLOT_SIZE)) + 1u;
        for (uint32_t j = 0; j < len; j++) data[j] = (uint8_t)rand();
        uint32_t n = opus_stream_samples(data, len);
        CHECK(n <= OPUS_MAX_SAMPLES, "too long");
        if (n == 0) continue;
        if (i % 50 == 0) opus_stream_restart(&os);
        rtp_packet_t p = { .payload = data, .payload_len = len, .seq = (uint16_t)i,
                           .timestamp = os.next + (uint32_t)(rnd() * 4.0) * 60u };
        CHECK(opus_stream_push(&os, &p, n, true), "no free slot");
        opus_out_t o;
        for (int j = 0; j < 100 && opus_stream_step(&os, true, &o) == OPUS_OUT; j++) {
            CHECK(o.n != 0 && o.n <= OPUS_MAX_SAMPLES, "output of %u samples", o.n);
            outs++;
        }
    }
    CHECK(opus_stream_samples(data, 0) == 0, "empty packet");
    printf("damaged packets        %u outputs, %u decoder errors\n", outs, os.stats.errors);
}

int main(void)
{
    result_t r;
    static const uint32_t frames[] = { 120, 240, 480, 960, 1920, 2880 };
    char name[32];

    for (int i = 0; i < 6; i++) {
        uint32_t n = frames[i];
        for (int ppm = -100; ppm <= 100; ppm += 200) {
            snprintf(name, sizeof(name), "%.1f ms %+d ppm", n / 48.0, ppm);
            r = run(&(scenario_t){ name, n, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, ppm, 100, 0, 0,
                                   0, 0, 0, 48, 12, false, false, 20 });
            double want = (n + 1 + 12 + opus_stream_time(n, 480)) / 48.0;
            CHECK(r.snap.stats.concealed == 0 && r.snap.stats.resyncs == 0 && r.opus.hidden == 0,
                  "a clean stream must play without gap");
            CHECK(fabs(r.lat_ms - want) < 0.15, "latency, expected %.2f ms", want);
            CHECK(fabs(r.snap.ppm - ppm) < 10.0, "ppm");
            CHECK(r.snr_db > 20.0, "distorted sine");
            CHECK(fabs(r.freq / FREQ - 1.0) < 5e-5, "frequency %.3f", r.freq);
        }
        snprintf(name, sizeof(name), "%.1f ms, loss 3%%", n / 48.0);
        r = run(&(scenario_t){ name, n, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 50, 100, 0.03, 0,
                               0, 0, 0, 48, 12, false, false, 20 });
        CHECK(r.snap.stats.lost > 3 && r.opus.hidden + 2 >= r.snap.stats.lost, "losses are hidden");
        CHECK(r.fill == 0, "and in time: %u samples missing", r.fill);
        CHECK(r.snap.stats.concealed + 2 * n >= r.opus.hidden * n &&
              r.snap.stats.concealed <= r.opus.hidden * n, "and counted");
        CHECK(r.snap.stats.resyncs == 0 && r.max_step < 0.2, "without resync nor click");
        snprintf(name, sizeof(name), "%.1f ms, ptp", n / 48.0);
        r = run(&(scenario_t){ name, n, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 0, 100, 0, 0,
                               0, 0, 0, n + 400, 12, false, true, 20 });
        CHECK(r.snap.on_media && fabs(r.lat_ms - (n + 400) / 48.0) < 0.01, "exact latency with ptp");
        CHECK(r.snap.stats.concealed == 0, "without gap");
    }

    r = run(&(scenario_t){ "reorder 5%", 120, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 50, 100, 0,
                           0.05, 0, 0, 0, 480, 12, false, false, 20 });
    CHECK(r.snap.stats.reordered > 100 && r.snap.stats.lost == 0, "reordering must be seen");
    CHECK(r.opus.hidden == 0 && r.late_concealed == 0, "and absorbed with enough latency");

    r = run(&(scenario_t){ "jitter 20 ms", 960, OPUS_APPLICATION_AUDIO, 64000, 50, 20000, 0, 0,
                           0, 0, 0, 2400, 12, false, false, 20 });
    CHECK(r.late_concealed == 0, "long latency against jitter");

    r = run(&(scenario_t){ "100 ms, loss 5%", 120, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 50, 100,
                           0.05, 0, 0, 0, 0, 4800, 12, false, false, 20 });
    CHECK(r.fill == 0, "many packets wait for a missing one");

    r = run(&(scenario_t){ "voice, loss 10%", 960, OPUS_APPLICATION_VOIP, 24000, 50, 100, 0.10, 0,
                           0, 0, 0, 2300, 12, true, false, 20 });
    CHECK(r.opus.fec > r.opus.hidden / 2u && r.fill == 0, "redundancy used");

    for (int i = 0; i < 2; i++) {
        r = run(&(scenario_t){ i ? "outage 1 s" : "outage 50 ms", 120, OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                               96000, 50, 100, 0, 0, 8, i ? 1000 : 50, 0, 48, 12, false, false, 20 });
        CHECK(r.late_concealed == 0 && r.snr_db > 20.0 && r.lat_ms < 5.0, "must recover");
    }

    r = run(&(scenario_t){ "sender restart", 480, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 50, 100, 0,
                           0, 0, 0, 8, 48, 12, false, false, 20 });
    CHECK(r.snap.stats.resyncs == 1 && r.snap.resync_last == JB_RESYNC_SSRC, "ssrc resync");
    CHECK(r.late_concealed == 0 && r.snr_db > 20.0, "must recover");

    for (int i = 0; i < 6; i++) {
        snprintf(name, sizeof(name), "%.1f ms, pre-skip", frames[i] / 48.0);
        r = run(&(scenario_t){ name, frames[i], OPUS_APPLICATION_RESTRICTED_LOWDELAY, 96000, 0, 100, 0, 0,
                               0, 0, 0, 48, 12, false, false, 5, 120 });
        /* 2.5 ms: the second packet has the timestamp of the first one */
        CHECK(r.opus.hidden == 0 && r.opus.too_late == 0 && r.snap.stats.resyncs == 1 &&
              r.snap.stats.concealed <= opus_stream_time(frames[i], 480) + 24u && r.max_step < 0.2, "overlapping start");
    }

    test_damaged();

    printf(failures ? "%d check(s) FAILED\n" : "all tests passed\n", failures);
    return failures != 0;
}
