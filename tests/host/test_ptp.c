/*
 * Host simulation of the PTP slave: masters with their own clock, a drifting
 * local clock, and a network with delay and jitter.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ptp_core.h"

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

/* --- local clock: true time seen through a crystal and the servo --- */

/* 64-bit mantissa on x86: a double is only good to 256 ns at this date */
static long double s_clock;
static double s_crystal_ppb, s_rate_ppb;

static void step(int64_t d) { s_clock += d; }
static void rate(int32_t ppb) { s_rate_ppb = ppb; }
static const ptp_clock_ops_t ops = { step, rate };

static double rnd(void) { return (double)rand() / ((double)RAND_MAX + 1.0); }

/* --- messages --- */

typedef struct {
    uint8_t id;        /* identity filled with this byte */
    uint8_t priority1;
    int     log_sync;  /* log2 of the interval in seconds */
    bool    one_step;
    int64_t correction; /* ns added by transparent clocks, declared */
    double  offset;    /* ns from true time */
    double  from, to;  /* seconds of activity */
    double  sync_to;   /* Sync messages stop here, 0: never */
} master_t;

#define BASE 1.7e9 /* s; split from the simulated time to keep doubles precise */

static void put(uint8_t *p, uint64_t v, int n)
{
    for (int i = n - 1; i >= 0; i--, v >>= 8) p[i] = (uint8_t)v;
}

static void header(uint8_t *m, int type, int len, const master_t *s, uint16_t seq, int log)
{
    memset(m, 0, 64);
    m[0] = (uint8_t)type; m[1] = 2; put(m + 2, (uint64_t)len, 2);
    memset(m + 20, s->id, 8); m[29] = 1;
    put(m + 30, seq, 2); m[33] = (uint8_t)log;
}

static void put_time(uint8_t *p, double ns) /* relative to BASE */
{
    int64_t t = llround(ns) + (int64_t)BASE * 1000000000LL;
    put(p, (uint64_t)(t / 1000000000LL), 6);
    put(p + 6, (uint64_t)(t % 1000000000LL), 4);
}

static int64_t local(void) { return (int64_t)llroundl(s_clock); }

typedef struct {
    const char *name;
    double crystal_ppm, delay_us, jitter_us, spike; /* spike: probability of +1 ms */
    double seconds;
    master_t m[2];
    int masters;
} scenario_t;

typedef struct { double worst, lock_at, worst_locked; ptp_core_t core; } result_t;

static int64_t base_ns(void) { return (int64_t)BASE * 1000000000LL; }

static result_t run(const scenario_t *s)
{
    static const uint8_t self[8] = { 2, 0x80, 0xE1, 0xFF, 0xFE, 1, 2, 3 };
    result_t r = { .lock_at = -1 };
    ptp_core_t *c = &r.core;
    const double dt = 1e-3;
    uint16_t seq[2] = { 0, 0 };

    srand(1);
    s_clock = 5e9; s_crystal_ppb = s->crystal_ppm * 1e3; s_rate_ppb = 0;
    ptp_core_init(c, &ops, self, 0);

    for (int64_t k = 1; k * dt < s->seconds; k++) {
        double t = (double)k * dt; /* true time, s */
        uint32_t ms = (uint32_t)k;
        uint8_t msg[64];
        s_clock += dt * 1e9 * (1.0 + (s_crystal_ppb + s_rate_ppb) * 1e-9);

        for (int i = 0; i < s->masters; i++) {
            const master_t *m = &s->m[i];
            if (t < m->from || t >= m->to) continue;
            if (k % 1000 == 7 * i) {
                header(msg, 0xB, 64, m, 0, 0);
                msg[47] = m->priority1; msg[48] = 6; msg[49] = 0x21; msg[52] = 128;
                memset(msg + 53, m->id, 8);
                ptp_core_rx(c, msg, 64, NULL, ms);
            }
            int period = (int)(1000 * pow(2, m->log_sync));
            if (k % period == 3 + i && (m->sync_to == 0 || t < m->sync_to)) {
                double delay = s->delay_us * 1e3 + rnd() * s->jitter_us * 1e3 +
                               (rnd() < s->spike ? 1e6 : 0);
                double t1 = t * 1e9 + m->offset - delay; /* received now */
                int64_t ts = local();
                header(msg, 0, 44, m, ++seq[i], m->log_sync);
                put(msg + 8, (uint64_t)(m->correction * 65536), 8);
                if (m->one_step) {
                    put_time(msg + 34, t1 - (double)m->correction);
                } else {
                    msg[6] = 2;
                }
                ptp_core_rx(c, msg, 44, &ts, ms);
                if (!m->one_step) {
                    header(msg, 8, 44, m, seq[i], m->log_sync);
                    put_time(msg + 34, t1 - (double)m->correction);
                    ptp_core_rx(c, msg, 44, NULL, ms);
                }
            }
        }
        if (k % 100 == 0) {
            uint8_t req[PTP_DELAY_REQ_LEN];
            ptp_core_poll(c, ms);
            if (ptp_core_delay_req(c, req, ms)) {
                int64_t t3 = local();
                for (int i = 0; i < s->masters; i++) {
                    const master_t *m = &s->m[i];
                    if (t < m->from || t >= m->to) continue;
                    double d = s->delay_us * 1e3 + rnd() * s->jitter_us * 1e3;
                    header(msg, 9, 54, m, (uint16_t)(req[30] << 8 | req[31]), m->log_sync);
                    put_time(msg + 34, t * 1e9 + m->offset + d);
                    memcpy(msg + 44, req + 20, 10);
                    if (k % 200 == 0) ptp_core_delay_sent(c, t3); /* both orders */
                    ptp_core_rx(c, msg, 54, NULL, ms);
                    if (k % 200 != 0) ptp_core_delay_sent(c, t3);
                }
            }
        }
        const ptp_master_t *best = ptp_core_master(c);
        if (c->locked && best != NULL) {
            double ref = t * 1e9;
            for (int i = 0; i < s->masters; i++) ref += best->port[0] == s->m[i].id ? s->m[i].offset : 0;
            double err = fabs((double)((int64_t)llroundl(s_clock) - base_ns()) - ref);
            if (r.lock_at < 0) r.lock_at = t;
            r.worst_locked = fmax(r.worst_locked, err);
            if (t > s->seconds / 2) r.worst = fmax(r.worst, err);
        }
    }
    printf("%-24s locked at %5.1f s, worst error %7.2f us (%7.2f once settled), delay %6.1f us, "
           "rate %+8.1f ppb, steps %u, spikes %u\n", s->name, r.lock_at, r.worst_locked / 1e3,
           r.worst / 1e3, (double)c->delay / 1e3, (double)c->integ, c->stats.steps, c->stats.spikes);
    return r;
}

static void test_garbage(void)
{
    static const uint8_t self[8] = { 1 };
    ptp_core_t c;
    ptp_core_init(&c, &ops, self, 0);
    srand(2);
    for (int i = 0; i < 300000; i++) {
        uint8_t  full[80];
        uint32_t len = (uint32_t)(rnd() * 80);
        for (int b = 0; b < 80; b++) full[b] = (uint8_t)rand();
        if (i % 4) { full[1] = 2; full[2] = 0; full[3] = (uint8_t)len; full[4] = 0; }
        if (i % 3 == 0) memset(full + 20, 7, 10);
        uint8_t *msg = malloc(len + 1u); /* exact size, so that ASan sees an overrun */
        memcpy(msg, full, len);
        int64_t ts = i;
        uint8_t req[PTP_DELAY_REQ_LEN];
        ptp_core_rx(&c, msg, len, i % 2 ? &ts : NULL, (uint32_t)i);
        ptp_core_poll(&c, (uint32_t)i);
        if (ptp_core_delay_req(&c, req, (uint32_t)i)) ptp_core_delay_sent(&c, i);
        free(msg);
    }
    CHECK(c.stats.malformed > 0, "malformed messages must be counted");
}

int main(void)
{
    const master_t m = { .id = 0x10, .priority1 = 128, .to = 1e9 };
    master_t fast = m, one = m, better = m, silent = m, shortly = m;
    result_t r;

    fast.log_sync = -3;
    one.one_step = true; one.correction = 12345;
    r = run(&(scenario_t){ "two-step, 1/s", 40, 20, 0, 0, 120, { m }, 1 });
    CHECK(r.lock_at > 0 && r.lock_at < 10, "lock time");
    CHECK(r.worst < 100, "error");
    CHECK(fabs((double)r.core.delay - 20e3) < 100, "path delay");
    CHECK(fabs((double)r.core.integ + 40e3) < 10, "rate");
    r = run(&(scenario_t){ "one-step, correction", -80, 20, 0, 0, 120, { one }, 1 });
    CHECK(r.worst < 100 && fabs((double)r.core.delay - 20e3) < 100, "error");
    r = run(&(scenario_t){ "8/s, hardware jitter", 40, 5, 0.1, 0, 120, { fast }, 1 });
    CHECK(r.lock_at < 10 && r.worst < 200, "error");
    r = run(&(scenario_t){ "8/s, software jitter", 40, 100, 40, 0, 120, { fast }, 1 });
    CHECK(r.lock_at < 12 && r.worst < 20e3, "error");
    r = run(&(scenario_t){ "1/s, software jitter", 40, 100, 40, 0, 240, { m }, 1 });
    CHECK(r.lock_at > 0 && r.worst < 30e3, "error");
    r = run(&(scenario_t){ "spikes of 1 ms", 40, 20, 1, 0.05, 240, { fast }, 1 });
    CHECK(r.worst < 2000 && r.core.stats.spikes > 20, "spikes must be ignored");

    better.id = 0x30; better.priority1 = 100; better.offset = 3e9; better.from = 40; better.to = 80;
    r = run(&(scenario_t){ "better master, 40..80 s", 40, 20, 0, 0, 160, { m, better }, 2 });
    CHECK(r.core.best >= 0 && ptp_core_master(&r.core)->port[0] == 0x10, "back to the first one");
    CHECK(r.core.locked && r.worst < 1000 && r.core.stats.steps == 6, "error");

    silent.sync_to = 60;
    r = run(&(scenario_t){ "no Sync after 60 s", 40, 20, 0, 0, 80, { silent }, 1 });
    CHECK(!r.core.locked && r.core.state == PTP_ACQUIRING, "must unlock");
    shortly.to = 60;
    r = run(&(scenario_t){ "master lost at 60 s", 40, 20, 0, 0, 80, { shortly }, 1 });
    CHECK(!r.core.locked && r.core.state == PTP_LISTENING, "must unlock");
    CHECK(fabs(s_rate_ppb + 40e3) < 10, "the rate is kept");

    /* another domain */
    ptp_core_t c;
    uint8_t msg[64];
    static const uint8_t self[8] = { 1 };
    ptp_core_init(&c, &ops, self, 5);
    for (uint32_t i = 0; i < 5; i++) {
        header(msg, 0xB, 64, &m, 0, 0);
        ptp_core_rx(&c, msg, 64, NULL, i);
    }
    CHECK(c.state == PTP_LISTENING, "other domain");
    for (uint32_t i = 0; i < 5; i++) {
        msg[4] = 5;
        ptp_core_rx(&c, msg, 64, NULL, i);
    }
    CHECK(c.state == PTP_ACQUIRING, "right domain");
    test_garbage();

    printf(failures ? "%d check(s) FAILED\n" : "all tests passed\n", failures);
    return failures != 0;
}
