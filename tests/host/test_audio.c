/*
 * Host simulation of the audio core: a sender and a receiver with independent
 * crystals, network jitter, loss, reordering and stalls.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jitter_buffer.h"
#include "rtp_parse.h"

#define FS        48000.0
#ifndef CPU_MHZ
#define CPU_MHZ   480
#endif
#define TIM_HZ    (CPU_MHZ * 0.5e6)
#define NOM       (CPU_MHZ * 1000u / 96u) /* timer ticks per sample */
#define TICK      12u
#define MAXQ      4096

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
    uint32_t packet;      /* samples */
    double   ppm;         /* sender offset relative to the receiver */
    double   jitter_us;   /* uniform network delay */
    double   loss;        /* probability */
    double   reorder;     /* probability */
    double   stall_at;    /* seconds, 0: none */
    double   stall_ms;
    double   restart_at;  /* new SSRC, 0: none */
    double   seconds;
    uint32_t latency;
    uint32_t margin;
    double   clock_err;   /* board timer error in ppm, calibrated within 20 ppm */
    double   media_from, media_to; /* PTP time available, seconds; 0, 0: never */
    double   media_noise_us;
    uint32_t media_offset; /* error of the timestamps, samples */
    double   media_step_at; /* the time is set 100 samples forward */
} scenario_t;

typedef struct {
    jb_snapshot_t snap;
    double   max_step;    /* largest output step, full scale = 1 */
    double   lat_min, lat_max; /* capture to DAC, ms, second half of the run */
    uint32_t late_concealed;   /* concealed in the second half */
    double   end_phase;        /* output time of the last sample - its timestamp, ms */
} result_t;

typedef struct {
    double   at;
    uint32_t len;
    uint8_t  data[12 + 2 * JB_MAX_L16];
} dgram_t;

static double rnd(void)
{
    return (double)rand() / ((double)RAND_MAX + 1.0);
}

static void make_packet(dgram_t *d, uint16_t seq, uint32_t ts, uint32_t ssrc, uint32_t n)
{
    uint8_t *b = d->data;
    b[0] = 0x80; b[1] = 96;
    b[2] = (uint8_t)(seq >> 8); b[3] = (uint8_t)seq;
    for (int i = 0; i < 4; i++) {
        b[4 + i] = (uint8_t)(ts >> (24 - 8 * i));
        b[8 + i] = (uint8_t)(ssrc >> (24 - 8 * i));
    }
    for (uint32_t i = 0; i < n; i++) {
        int16_t v = (int16_t)lrint(30000.0 * sin(2.0 * M_PI * 440.0 * (double)(int32_t)(ts + i) / FS));
        b[12 + 2 * i] = (uint8_t)((uint16_t)v >> 8);
        b[13 + 2 * i] = (uint8_t)v;
    }
    d->len = 12u + 2u * n;
}

static result_t run(const scenario_t *s)
{
    static jb_t jb;
    static uint16_t ring[JB_SIZE];
    static jb_store_t mem;
    static dgram_t q[MAXQ];
    uint32_t qh = 0, qt = 0;

    srand(1);
    jb_init(&jb, ring, &mem, (uint32_t)FS, NOM, TICK);
    jb_set_latency(&jb, s->latency, s->margin);
    const double tim_hz = TIM_HZ * (1.0 + s->clock_err * 1e-6);
    jb_set_period(&jb, (uint32_t)(NOM * 65536.0 * (1.0 + (s->clock_err ? s->clock_err + 20.0 : 0.0) * 1e-6)));

    result_t r = { .lat_min = 1e9, .lat_max = -1e9 };
    const uint32_t ts0 = 0xFFFFF000u; /* crosses the 32-bit wrap */
    double   fs_tx = FS * (1.0 + s->ppm * 1e-6);
    double   t = 0.0, sent_until = 0.0;
    uint32_t k = 0, rd = 0, ssrc = 0x1234;
    uint16_t seq = 65000;
    uint32_t pattern[2 * TICK];
    for (uint32_t i = 0; i < 2 * TICK; i++) pattern[i] = NOM;
    double prev = 0.0, last_arrival = 0.0;
    bool restarted = false;
    uint32_t mid_concealed = 0;
    bool mid = false;

    while (t < s->seconds) {
        double period = pattern[rd % (2 * TICK)] / tim_hz;

        /* packets produced up to the end of this sample period */
        while (sent_until <= t + period) {
            double sent = (double)(k + s->packet) / fs_tx;
            sent_until = sent;
            if (s->restart_at > 0 && sent > s->restart_at && !restarted) {
                restarted = true; ssrc++; seq = 7;
            }
            if (rnd() >= s->loss) {
                dgram_t *d = &q[qh % MAXQ];
                make_packet(d, seq, ts0 + k, ssrc, s->packet);
                d->at = sent + rnd() * s->jitter_us * 1e-6;
                if (s->stall_at > 0 && sent > s->stall_at &&
                    sent < s->stall_at + s->stall_ms * 1e-3) {
                    d->at = s->stall_at + s->stall_ms * 1e-3;
                }
                if (d->at < last_arrival) d->at = last_arrival; /* FIFO network */
                last_arrival = d->at;
                qh++;
                if (rnd() < s->reorder && qh - qt >= 2) { /* swap with previous */
                    dgram_t tmp = q[(qh - 2) % MAXQ];
                    double a = tmp.at, b = d->at;
                    q[(qh - 2) % MAXQ] = *d; *d = tmp;
                    q[(qh - 2) % MAXQ].at = a; d->at = b;
                }
            }
            seq++;
            k += s->packet;
        }

        while (qt != qh && q[qt % MAXQ].at < t + period) {
            dgram_t *d = &q[qt++ % MAXQ];
            rtp_packet_t p;
            CHECK(rtp_parse(d->data, d->len, &p), "parse");
            double frac = (d->at - t) / period;
            bool   ptp = d->at > s->media_from && d->at < s->media_to;
            double now = (d->at + (2.0 * rnd() - 1.0) * s->media_noise_us * 1e-6) * FS +
                         (s->media_step_at > 0 && d->at > s->media_step_at ? 100.0 : 0.0);
            jb_media_t media = { ts0 + s->media_offset + (uint32_t)floor(now),
                                 (float)(now - floor(now)) };
            jb_rx(&jb, &p, rd, (float)(frac < 0 ? 0 : frac), ptp ? &media : NULL);
        }

        /* the DMA consumes cell rd at the end of the period */
        bool real = (jb.cell[rd & JB_MASK] & 3u) == 1u;
        double v = ((double)ring[rd & JB_MASK] - 32768.0) / 32768.0;
        double step = fabs(v - prev);
        if (step > r.max_step) r.max_step = step;
        prev = v;
        t += period;
        rd++;

        if (!mid && t > s->seconds / 2) {
            mid = true;
            mid_concealed = jb.stats.concealed;
        }
        if (mid && jb.active && real) {
            uint32_t ts = rd - 1u + jb.ts_offset;
            double lat = (t + 1.0 / FS - (double)(uint32_t)(ts - ts0) / fs_tx) * 1e3;
            if (lat < r.lat_min) r.lat_min = lat;
            if (lat > r.lat_max) r.lat_max = lat;
            r.end_phase = lat;
        }

        if (rd % TICK == 0) { /* half / full transfer interrupt of the ARR DMA */
            uint32_t half = (rd / TICK + 1u) % 2u;
            jb_tick(&jb, rd);
            for (uint32_t i = 0; i < TICK; i++) {
                pattern[half * TICK + i] = jb_next_period(&jb);
            }
        }
    }
    jb_snapshot(&jb, &r.snap, false);
    r.late_concealed = r.snap.stats.concealed - mid_concealed;

    const jb_stats_t *st = &r.snap.stats;
    printf("%-22s lat %.3f..%.3f ms  ppm %+7.2f  margin %5.1f/%5.1f  lost %u late %u "
           "reord %u conceal %u gaps %u resync %u(%s) step %.3f\n",
           s->name, r.lat_min, r.lat_max, (double)r.snap.ppm, (double)r.snap.margin_f,
           (double)r.snap.target, st->lost, st->late, st->reordered, st->concealed,
           st->gaps, st->resyncs, jb_resync_name(r.snap.resync_last), r.max_step);
    CHECK(st->underruns == 0, "tick underruns %u", st->underruns);
    return r;
}

static void test_parser(void)
{
    dgram_t d;
    rtp_packet_t p;
    make_packet(&d, 1, 2, 3, 12);
    CHECK(rtp_parse(d.data, d.len, &p) && p.payload_len == 24 && p.seq == 1 &&
          p.timestamp == 2 && p.ssrc == 3 && p.payload_type == 96, "basic header");
    CHECK(!rtp_parse(d.data, 11, &p), "short packet");
    d.data[0] = 0x40;
    CHECK(!rtp_parse(d.data, d.len, &p), "bad version");
    d.data[0] = 0x8F;
    CHECK(!rtp_parse(d.data, d.len, &p), "CSRC list longer than packet");
    d.data[0] = 0x81;
    CHECK(rtp_parse(d.data, d.len, &p) && p.payload_len == 20, "one CSRC");
    d.data[0] = 0xA0; d.data[d.len - 1] = 4;
    CHECK(rtp_parse(d.data, d.len, &p) && p.payload_len == 20, "padding");
    d.data[d.len - 1] = 0;
    CHECK(!rtp_parse(d.data, d.len, &p), "zero padding length");
    d.data[d.len - 1] = 200;
    CHECK(!rtp_parse(d.data, d.len, &p), "padding longer than payload");
    d.data[0] = 0x90; d.data[14] = 0; d.data[15] = 1;
    CHECK(rtp_parse(d.data, d.len, &p) && p.payload_len == 16, "extension");
    d.data[14] = 0xFF;
    CHECK(!rtp_parse(d.data, d.len, &p), "extension longer than packet");
}

static void test_sigma_delta(void)
{
    static jb_t jb;
    static uint16_t ring[JB_SIZE];
    static jb_store_t mem;
    jb_init(&jb, ring, &mem, (uint32_t)FS, NOM, TICK);
    jb.period_q16 = (uint32_t)(NOM * 65536.0 * (1.0 - 37.5e-6));
    double sum = 0.0, worst = 0.0, ideal = jb.period_q16 / 65536.0;
    for (uint32_t i = 1; i <= 480000u; i++) {
        uint32_t p = jb_next_period(&jb);
        CHECK(p == NOM || p == NOM - 1u, "period %u", p);
        sum += p;
        worst = fmax(worst, fabs(sum - ideal * i));
    }
    CHECK(worst <= 1.0, "accumulated phase error %.3f ticks", worst);
    printf("sigma-delta            worst phase error %.3f timer ticks\n", worst);
}

static void test_tone(void)
{
    static jb_t jb;
    static uint16_t ring[JB_SIZE];
    static jb_store_t mem;
    jb_init(&jb, ring, &mem, (uint32_t)FS, NOM, TICK);
    jb_set_tone(&jb, 1000);
    const uint32_t start = jb.walk; /* already finalized silence */
    double err = 0.0;
    for (uint32_t rd = 0; rd < 4800; rd++) {
        if (rd % TICK == 0) jb_tick(&jb, rd);
        if (rd >= start) {
            double want = 32767.0 * sin(2.0 * M_PI * 1000.0 * (rd - start) / FS);
            err = fmax(err, fabs(want - ((double)ring[rd & JB_MASK] - 32768.0)));
        }
    }
    CHECK(err < 16.0, "tone error %.1f LSB16", err);
}

int main(void)
{
    result_t r;

    test_parser();
    test_sigma_delta();
    test_tone();

    static const scenario_t clean[] = {
        { "250us +0ppm",    12,    0,  50, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "250us +100ppm",  12,  100,  50, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "250us -100ppm",  12, -100,  50, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "250us jitter500",12,   30, 500, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "125us +100ppm",   6,  100,  50, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "1ms +100ppm",    48,  100,  50, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "1ms -100ppm",    48, -100,  50, 0, 0, 0, 0, 0, 40, 48, 12 },
        { "250us board +1.6%",12, 50,  50, 0, 0, 0, 0, 0, 40, 48, 12, 16000 },
        { "250us board -1.6%",12, 50,  50, 0, 0, 0, 0, 0, 40, 48, 12, -16000 },
    };
    for (size_t i = 0; i < sizeof(clean) / sizeof(clean[0]); i++) {
        const scenario_t *s = &clean[i];
        r = run(s);
        double want = s->packet == 48 ? 61.0 / 48.0 : 1.0;
        CHECK(r.snap.stats.concealed == 0, "concealed samples");
        CHECK(r.snap.stats.resyncs == 0, "unexpected resync");
        CHECK(r.snap.tracking, "not tracking");
        CHECK(fabs(r.snap.ppm - s->ppm - (s->clock_err ? 20.0 : 0.0)) < 10.0, "ppm estimate");
        /* the control loop holds the mean arrival margin, jitter included */
        CHECK(r.lat_max < want + s->jitter_us * 1e-3 + 0.06, "latency too high");
        CHECK(r.lat_min > want - 0.06, "latency too low");
        CHECK(r.max_step < 0.06, "output discontinuity");
    }

    r = run(&(scenario_t){ "loss 1%", 12, 50, 50, 0.01, 0, 0, 0, 0, 40, 48, 12 });
    CHECK(r.snap.stats.lost > 1000, "losses must be seen");
    CHECK(r.snap.stats.concealed == 12u * r.snap.stats.lost ||
          r.snap.stats.concealed + 24u > 12u * r.snap.stats.lost, "concealment count");
    CHECK(r.snap.stats.resyncs == 0, "loss must not resync");
    CHECK(r.max_step < 0.12, "click on loss");

    r = run(&(scenario_t){ "reorder 2%", 12, 50, 20, 0, 0.02, 0, 0, 0, 40, 48, 12 });
    CHECK(r.snap.stats.reordered > 1000, "reordering must be seen");
    /* only the packets swapped at stream start may be cut */
    CHECK(r.late_concealed == 0 && r.snap.stats.concealed < 12, "reordering must be absorbed");
    CHECK(r.max_step < 0.12, "click on reordering");

    r = run(&(scenario_t){ "stall 8ms", 12, 50, 50, 0, 0, 10, 8, 0, 40, 48, 12 });
    CHECK(r.snap.stats.resyncs == 0, "short stall must keep the time base");
    CHECK(r.late_concealed == 0, "must recover");

    r = run(&(scenario_t){ "stall 60ms", 12, 50, 50, 0, 0, 10, 60, 0, 40, 48, 12 });
    CHECK(r.late_concealed == 0, "must recover");
    CHECK(r.lat_max < 1.2, "latency must come back");

    r = run(&(scenario_t){ "outage 500ms", 12, 50, 50, 0, 0, 10, 500, 0, 40, 48, 12 });
    CHECK(r.late_concealed == 0, "must recover");
    CHECK(r.lat_max < 1.2, "latency must come back");

    r = run(&(scenario_t){ "sender restart", 12, 50, 50, 0, 0, 0, 0, 10, 40, 48, 12 });
    CHECK(r.snap.stats.resyncs == 1 && r.snap.resync_last == JB_RESYNC_SSRC, "ssrc resync");
    CHECK(r.late_concealed == 0, "must recover");

    /* --- media clock --- */
    static const scenario_t ptp[] = {
        { "ptp 250us",         12, 0,  50, 0, 0, 0, 0, 0, 40, 48, 12, 0, 0, 41, 0.5 },
        { "ptp board +1.6%",   12, 0,  50, 0, 0, 0, 0, 0, 40, 48, 12, 16000, 0, 41, 0.5 },
        { "ptp jitter 400us",  12, 0, 400, 0, 0, 0, 0, 0, 40, 48, 12, 500, 0, 41, 0.5 },
        { "ptp noise 10us",    12, 0,  50, 0, 0, 0, 0, 0, 40, 48, 12, 0, 0, 41, 10 },
        { "ptp 1ms, lat 2ms",  48, 0, 300, 0, 0, 0, 0, 0, 40, 96, 12, 0, 0, 41, 0.5 },
    };
    for (size_t i = 0; i < sizeof(ptp) / sizeof(ptp[0]); i++) {
        const scenario_t *s = &ptp[i];
        r = run(s);
        double want = s->latency / 48.0, tol = s->media_noise_us > 5 ? 0.005 : 0.002;
        CHECK(r.snap.on_media, "must follow the media clock");
        CHECK(fabs(r.lat_min - want) < tol && fabs(r.lat_max - want) < tol, "latency must be exact");
        CHECK(r.snap.stats.concealed == 0 && r.snap.stats.resyncs == 0, "must play without gap");
    }

    r = run(&(scenario_t){ "ptp, other timestamps", 12, 50, 50, 0, 0, 0, 0, 0, 40, 48, 12, 0,
                           0, 41, 0.5, 123456789 });
    CHECK(!r.snap.on_media && r.snap.media_seen, "unrelated timestamps: adaptive");
    CHECK(r.snap.stats.concealed == 0 && r.snap.stats.resyncs == 0, "without any effect");

    r = run(&(scenario_t){ "ptp, 1ms lat 1ms", 48, 0, 50, 0, 0, 0, 0, 0, 40, 48, 12, 0, 0, 41, 0.5 });
    CHECK(!r.snap.on_media && r.snap.media_lead < 4 && r.snap.media_lead > -8, "latency too short: adaptive");
    CHECK(r.snap.stats.concealed == 0 && r.snap.stats.resyncs == 0, "without any effect");

    r = run(&(scenario_t){ "ptp from 10 to 15 s", 12, 0, 50, 0, 0, 0, 0, 0, 40, 48, 12, 0, 10, 15, 0.5 });
    CHECK(!r.snap.on_media && r.snap.stats.resyncs <= 1, "ptp lost: adaptive, no resync");
    CHECK(r.late_concealed == 0 && r.max_step < 0.12, "ptp lost: no gap");

    r = run(&(scenario_t){ "ptp from 10 s", 12, 0, 50, 0, 0, 0, 0, 0, 40, 48, 12, 0, 10, 41, 0.5 });
    CHECK(r.snap.on_media && fabs(r.end_phase - 1.0) < 0.002, "ptp found while playing");

    r = run(&(scenario_t){ "ptp time set", 12, 0, 50, 0, 0, 0, 0, 0, 40, 192, 12, 0, 0, 41, 0.5, 0, 15 });
    CHECK(r.snap.on_media && r.snap.stats.resyncs == 1 &&
          r.snap.resync_last == JB_RESYNC_MEDIA, "ptp time set: one resync");
    CHECK(r.late_concealed == 0, "must recover");

    r = run(&(scenario_t){ "ptp, loss 1%", 12, 0, 50, 0.01, 0, 0, 0, 0, 40, 48, 12, 0, 0, 41, 0.5 });
    CHECK(r.snap.on_media && r.snap.stats.resyncs == 0, "loss must not resync");

    r = run(&(scenario_t){ "ptp, sender drifts", 12, -100, 50, 0, 0, 0, 0, 0, 40, 48, 12, 0, 0, 41, 0.5 });
    CHECK(!r.snap.on_media && r.late_concealed == 0, "sender without ptp: adaptive in the end");
    CHECK(r.snap.stats.resyncs == 1 && r.snap.stats.concealed < 1000, "and quickly");

    printf(failures ? "%d check(s) FAILED\n" : "all tests passed\n", failures);
    return failures != 0;
}
