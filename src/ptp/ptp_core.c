#include "ptp_core.h"

#include <stddef.h>
#include <string.h>

enum { MSG_SYNC = 0x0, MSG_DELAY_REQ = 0x1, MSG_FOLLOW_UP = 0x8, MSG_DELAY_RESP = 0x9, MSG_ANNOUNCE = 0xB };

#define HEADER_LEN        34u
#define TIMESTAMP_LEN     44u /* header and one timestamp */
#define DELAY_RESP_LEN    54u
#define ANNOUNCE_LEN      64u
#define FLAG_TWO_STEP     0x02u

#define SYNC_TIMEOUT_MIN  3000u  /* ms */
#define RATE_TIME_NS      1000000000LL /* shortest rate measurement */
#define STEP_NS           1000000LL    /* beyond, the clock is set again */
#define LOCK_NS           50000.0f     /* mean offset */
#define UNLOCK_NS         150000.0f
#define SPIKE_FLOOR_NS    2000.0f
#define SPIKE_RUN_MAX     2u
#define FAST_TIME_S       10.0f
#define KP_FAST           0.7f /* ppb per ns, i.e. 1/s */
#define KP_SLOW           0.3f
#define INTEG_MAX         300000.0f /* ppb */

/* ------------------------------------------------------------------ bytes */

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* The upper 16 bits of the seconds are ignored: zero until the year 2106 */
static bool get_time(const uint8_t *p, int64_t *ns)
{
    uint32_t nanos = be32(p + 6);
    *ns = (int64_t)be32(p + 2) * 1000000000LL + (int64_t)nanos;
    return nanos < 1000000000u;
}

/* correctionField: 2^-16 ns */
static int64_t get_correction(const uint8_t *msg)
{
    uint64_t v = ((uint64_t)be32(msg + 8) << 32) | be32(msg + 12);
    return (int64_t)v >> 16;
}

/* 2^log seconds, in ms. Values out of the usual range are clamped. */
static uint32_t interval_ms(uint8_t raw)
{
    int32_t log2s = (int8_t)raw;
    log2s = log2s < -7 ? -7 : (log2s > 4 ? 4 : log2s);
    return log2s >= 0 ? 1000u << log2s : 1000u >> -log2s;
}

static int64_t abs64(int64_t v)
{
    return v < 0 ? -v : v;
}

static uint32_t rnd(ptp_core_t *c)
{
    c->seed = c->seed * 1664525u + 1013904223u;
    return c->seed >> 16;
}

/* ------------------------------------------------------------------ servo */

/* Forget the exchange in progress, and the answer on its way */
static void cancel_delay(ptp_core_t *c)
{
    c->have_t3 = false;
    c->have_t4 = false;
    c->delay_seq++;
}

/* Measure everything again. The rate already learnt is kept. */
static void restart(ptp_core_t *c, ptp_state_t state)
{
    c->state      = state;
    c->locked     = false;
    c->have_first = false;
    c->have_diff  = false;
    c->sync_wait  = false;
    c->spike_run  = 0;
    c->delay_next_ms = 0;
    c->delay_count = 0;
    cancel_delay(c);
    c->ops->rate((int32_t)c->integ);
}

static void step(ptp_core_t *c, int64_t delta)
{
    c->ops->step(delta);
    c->diff += delta;
    cancel_delay(c);
    c->stats.steps++;
}

static float clampf(float x, float max)
{
    return x < -max ? -max : (x > max ? max : x);
}

/*
 * First the rate, from two measurements, so that the path delay is not blurred
 * by the drift between its messages; then the time; then, with the delay, the
 * time again. This takes 2 to 4 seconds.
 */
static void acquire(ptp_core_t *c, int64_t t1)
{
    if (!c->have_first) {
        c->have_first = true;
        c->first_diff = c->diff;
        c->first_t1   = t1;
        return;
    }
    if (c->delay_count != 0u) {
        step(c, c->delay - c->diff);
        c->state     = PTP_TRACKING;
        c->noise     = 20000.0f;
        c->tracked   = 0.0f;
        c->spike_run = 0;
        c->offset    = 0;
        return;
    }
    int64_t elapsed = t1 - c->first_t1;
    if (elapsed < 0) { /* the time of the master has changed */
        c->have_first = false;
        return;
    }
    if (c->delay_next_ms == 0u && elapsed >= RATE_TIME_NS) {
        float ppb = (float)(c->diff - c->first_diff) * 1e9f / (float)elapsed;
        c->integ = clampf(c->integ - ppb, INTEG_MAX);
        c->ops->rate((int32_t)c->integ);
        step(c, -c->diff);
        c->delay_count = 0;
        c->delay_next_ms = c->sync_ms | 1u; /* requests start now; 0 means stopped */
    }
}

static void track(ptp_core_t *c, float dt)
{
    c->offset = c->diff - c->delay;
    float off = (float)c->offset;
    float mag = off < 0.0f ? -off : off;

    if (mag > 4.0f * c->noise + SPIKE_FLOOR_NS && c->spike_run < SPIKE_RUN_MAX) {
        c->spike_run++;
        c->stats.spikes++;
        return;
    }
    c->spike_run = 0;
    if (abs64(c->offset) > STEP_NS) {
        restart(c, PTP_ACQUIRING);
        return;
    }
    c->noise   += (mag - c->noise) / 8.0f;
    c->tracked += dt;

    /* Critically damped, and slow enough for the rate of the Sync messages */
    float kp = c->tracked < FAST_TIME_S ? KP_FAST : KP_SLOW;
    if (kp * dt > KP_FAST) {
        kp = KP_FAST / dt;
    }
    c->integ = clampf(c->integ - 0.25f * kp * kp * off * dt, INTEG_MAX);
    c->ops->rate((int32_t)(c->integ - clampf(kp * off, INTEG_MAX)));

    if (c->noise < LOCK_NS) {
        c->locked = c->locked || c->tracked >= 1.0f;
    } else if (c->noise > UNLOCK_NS) {
        c->locked = false;
    }
}

/* t1 and t2 are known, without the corrections */
static void sync_done(ptp_core_t *c, int64_t t1)
{
    bool  had = c->have_diff;
    float dt  = (float)(t1 - c->last_t1) * 1e-9f;

    c->sync_wait = false;
    c->diff      = c->sync_rx - t1;
    c->have_diff = true;
    c->last_t1   = t1;
    c->stats.syncs++;
    if (c->state == PTP_ACQUIRING) {
        acquire(c, t1);
    } else if (had) {
        track(c, dt < 0.0f ? 0.0f : (dt > 4.0f ? 4.0f : dt));
    }
}

/* t1, t2, t3, t4 are known */
static void delay_done(ptp_core_t *c)
{
    if (!c->have_t3 || !c->have_t4 || !c->have_diff) {
        return;
    }
    c->have_t3 = false;
    c->have_t4 = false;
    int64_t d = (c->diff + (c->t4 - c->t3)) / 2;
    if (d < -STEP_NS || d > 1000000000LL) {
        return; /* the master has changed its time between the messages */
    }
    c->delays[c->delay_count++ % PTP_DELAY_HISTORY] = d;
    c->stats.delays++;

    int64_t  s[PTP_DELAY_HISTORY];
    uint32_t n = c->delay_count < PTP_DELAY_HISTORY ? c->delay_count : PTP_DELAY_HISTORY;
    for (uint32_t i = 0; i < n; i++) { /* insertion sort */
        uint32_t j = i;
        for (; j > 0u && s[j - 1u] > c->delays[i]; j--) {
            s[j] = s[j - 1u];
        }
        s[j] = c->delays[i];
    }
    int64_t median = n % 2u ? s[n / 2u] : (s[n / 2u - 1u] + s[n / 2u]) / 2;
    c->delay = median < 0 ? 0 : median;
}

/* ---------------------------------------------------------- best master */

/* < 0 if a is better than b */
static int compare(const ptp_master_t *a, const ptp_master_t *b)
{
    const ptp_dataset_t *x = &a->data, *y = &b->data;
    int same = memcmp(x->identity, y->identity, sizeof(x->identity));
    int d = 0;
    if (same != 0) { /* two grandmasters */
        d = d ? d : (int)x->priority1 - (int)y->priority1;
        d = d ? d : (int)x->clock_class - (int)y->clock_class;
        d = d ? d : (int)x->accuracy - (int)y->accuracy;
        d = d ? d : (int)x->variance - (int)y->variance;
        d = d ? d : (int)x->priority2 - (int)y->priority2;
        return d ? d : same;
    }
    d = (int)x->steps_removed - (int)y->steps_removed; /* two paths to the same one */
    return d ? d : memcmp(a->port, b->port, sizeof(a->port));
}

static void select_master(ptp_core_t *c, uint32_t now_ms)
{
    int best = -1;
    for (int i = 0; i < (int)PTP_MASTERS; i++) {
        ptp_master_t *m = &c->masters[i];
        if (m->used && now_ms - m->last_ms > m->timeout_ms) {
            m->used = false;
        }
        /* Two announces are needed, so that a stray one changes nothing */
        if (m->used && m->count >= 2u && (best < 0 || compare(m, &c->masters[best]) < 0)) {
            best = i;
        }
    }
    if (best != c->best) {
        c->best = best;
        restart(c, best < 0 ? PTP_LISTENING : PTP_ACQUIRING);
        c->delay_period_ms = 1000;
        c->sync_ms         = now_ms;
        c->sync_timeout_ms = SYNC_TIMEOUT_MIN;
    }
}

static void on_announce(ptp_core_t *c, const uint8_t *msg, uint32_t now_ms)
{
    ptp_master_t *slot = NULL, *worst = NULL;
    for (uint32_t i = 0; i < PTP_MASTERS; i++) {
        ptp_master_t *m = &c->masters[i];
        if (m->used && memcmp(m->port, msg + 20, sizeof(m->port)) == 0) {
            slot = m;
            break;
        }
        if (!m->used) {
            slot = slot != NULL ? slot : m;
        } else if ((int)i != c->best && (worst == NULL || compare(m, worst) > 0)) {
            worst = m;
        }
    }
    ptp_master_t m = {
        .used       = true,
        .last_ms    = now_ms,
        .timeout_ms = 3u * interval_ms(msg[33]) + 500u,
        .count      = 1,
        .data       = { .priority1 = msg[47], .clock_class = msg[48], .accuracy = msg[49],
                        .variance = be16(msg + 50), .priority2 = msg[52],
                        .steps_removed = be16(msg + 61) },
    };
    memcpy(m.port, msg + 20, sizeof(m.port));
    memcpy(m.data.identity, msg + 53, sizeof(m.data.identity));
    if (m.data.steps_removed >= 255u || memcmp(m.port, c->identity, sizeof(c->identity)) == 0) {
        return;
    }
    if (slot == NULL) { /* full: keep the best ones */
        if (worst == NULL || compare(&m, worst) >= 0) {
            return;
        }
        slot = worst;
    } else if (slot->used) {
        m.count = slot->count + 1u;
    }
    *slot = m;
    select_master(c, now_ms);
}

/* --------------------------------------------------------------- messages */

static bool from_master(const ptp_core_t *c, const uint8_t *msg)
{
    return c->best >= 0 && memcmp(c->masters[c->best].port, msg + 20, 10) == 0;
}

void ptp_core_rx(ptp_core_t *c, const uint8_t *msg, uint32_t len, const int64_t *rx_ts,
                 uint32_t now_ms)
{
    if (len < HEADER_LEN || be16(msg + 2) > len || (msg[1] & 0x0Fu) != 2u) {
        c->stats.malformed++;
        return;
    }
    if (msg[4] != c->domain || c->state == PTP_OFF) {
        return;
    }
    uint32_t length = be16(msg + 2); /* the rest is padding */
    uint32_t type   = msg[0] & 0x0Fu;
    uint32_t wanted = type == MSG_ANNOUNCE ? ANNOUNCE_LEN : type == MSG_DELAY_RESP ? DELAY_RESP_LEN
                    : type == MSG_SYNC || type == MSG_FOLLOW_UP ? TIMESTAMP_LEN : 0u;
    if (wanted == 0u) {
        return; /* requests of other slaves, management... */
    }
    int64_t t = 0;
    if (length < wanted || (type != MSG_ANNOUNCE && !get_time(msg + 34, &t))) {
        c->stats.malformed++;
        return;
    }
    if (type == MSG_ANNOUNCE) {
        on_announce(c, msg, now_ms);
        return;
    }
    if (!from_master(c, msg)) {
        return;
    }

    uint16_t seq = be16(msg + 30);
    switch (type) {
    case MSG_SYNC:
        c->sync_wait = false;
        if (rx_ts == NULL) {
            c->stats.no_timestamp++;
            return;
        }
        c->sync_ms = now_ms;
        c->sync_timeout_ms = 4u * interval_ms(msg[33]);
        if (c->sync_timeout_ms < SYNC_TIMEOUT_MIN) {
            c->sync_timeout_ms = SYNC_TIMEOUT_MIN;
        }
        c->sync_rx = *rx_ts - get_correction(msg);
        if (msg[6] & FLAG_TWO_STEP) {
            c->sync_wait = true;
            c->sync_seq  = seq;
        } else {
            sync_done(c, t);
        }
        break;
    case MSG_FOLLOW_UP:
        if (c->sync_wait && seq == c->sync_seq) {
            sync_done(c, t + get_correction(msg));
        }
        break;
    case MSG_DELAY_RESP:
        if (seq == c->delay_seq && memcmp(msg + 44, c->identity, sizeof(c->identity)) == 0 &&
            be16(msg + 52) == 1u) {
            c->t4      = t - get_correction(msg);
            c->have_t4 = true;
            c->delay_period_ms = interval_ms(msg[33]);
            delay_done(c);
        }
        break;
    default:
        break;
    }
}

bool ptp_core_delay_req(ptp_core_t *c, uint8_t msg[PTP_DELAY_REQ_LEN], uint32_t now_ms)
{
    if (c->best < 0 || !c->have_diff || c->delay_next_ms == 0u ||
        (int32_t)(now_ms - c->delay_next_ms) < 0) {
        return false;
    }
    /* Between 0.5 and 1.5 period, so that the slaves do not answer together */
    c->delay_next_ms = now_ms + c->delay_period_ms / 2u + rnd(c) % (c->delay_period_ms + 1u);
    c->delay_next_ms |= 1u;
    c->have_t3 = false;
    c->have_t4 = false;
    c->delay_seq++;

    memset(msg, 0, PTP_DELAY_REQ_LEN);
    msg[0] = MSG_DELAY_REQ;
    msg[1] = 2;
    msg[3] = PTP_DELAY_REQ_LEN;
    msg[4] = c->domain;
    memcpy(msg + 20, c->identity, sizeof(c->identity));
    msg[29] = 1; /* port number */
    msg[30] = (uint8_t)(c->delay_seq >> 8);
    msg[31] = (uint8_t)c->delay_seq;
    msg[32] = 1;    /* controlField */
    msg[33] = 0x7F; /* interval unknown */
    return true;
}

void ptp_core_delay_sent(ptp_core_t *c, int64_t t3)
{
    c->t3      = t3;
    c->have_t3 = true;
    delay_done(c);
}

void ptp_core_poll(ptp_core_t *c, uint32_t now_ms)
{
    if (c->state == PTP_OFF) {
        return;
    }
    select_master(c, now_ms);
    if (c->best >= 0 && now_ms - c->sync_ms > c->sync_timeout_ms &&
        (c->state == PTP_TRACKING || c->have_first)) {
        restart(c, PTP_ACQUIRING); /* announced, but no time any more */
    }
}

const ptp_master_t *ptp_core_master(const ptp_core_t *c)
{
    return c->best < 0 ? NULL : &c->masters[c->best];
}

void ptp_core_init(ptp_core_t *c, const ptp_clock_ops_t *ops, const uint8_t identity[8],
                   uint8_t domain)
{
    memset(c, 0, sizeof(*c));
    c->ops    = ops;
    c->domain = domain;
    c->best   = -1;
    memcpy(c->identity, identity, sizeof(c->identity));
    c->seed   = be32(identity + 4) | 1u;
    restart(c, PTP_LISTENING);
}
