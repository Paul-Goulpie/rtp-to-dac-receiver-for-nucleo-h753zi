/*
 * Small text helpers shared by the shell and the web interface.
 */
#ifndef FMT_H
#define FMT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "app_config.h"

#define SAMPLES_TO_US(s) ((float)(s) * (1e6f / (float)AUDIO_FS_HZ))
#define SAMPLES_TO_MS(s) ((float)(s) * (1e3f / (float)AUDIO_FS_HZ))
#define US_TO_SAMPLES(u) (((uint32_t)(u) * (AUDIO_FS_HZ / 1000u) + 500u) / 1000u)

typedef struct { char s[16]; } fix_t;

/* Fixed-point text, so that printf does not need float support */
static inline fix_t fix(float v, unsigned decimals)
{
    fix_t f;
    uint32_t scale = 1;
    for (unsigned i = 0; i < decimals; i++) {
        scale *= 10u;
    }
    bool neg = v < 0.0f;
    uint32_t u = (uint32_t)((neg ? -v : v) * (float)scale + 0.5f);
    if (decimals == 0u) {
        snprintf(f.s, sizeof(f.s), "%s%lu", neg ? "-" : "", (unsigned long)u);
    } else {
        snprintf(f.s, sizeof(f.s), "%s%lu.%0*lu", neg ? "-" : "", (unsigned long)(u / scale),
                 (int)decimals, (unsigned long)(u % scale));
    }
    return f;
}

typedef struct { char s[24]; } clkid_t;

/* PTP clock identity, the usual way: 001122.fffe.334455 */
static inline clkid_t clock_id_str(const uint8_t id[8])
{
    clkid_t t;
    snprintf(t.s, sizeof(t.s), "%02x%02x%02x.%02x%02x.%02x%02x%02x", id[0], id[1], id[2], id[3],
             id[4], id[5], id[6], id[7]);
    return t;
}

typedef struct { char s[16]; } ipstr_t;

static inline ipstr_t ip_str(uint32_t ip) /* network order */
{
    ipstr_t t;
    snprintf(t.s, sizeof(t.s), "%u.%u.%u.%u", (unsigned)(ip & 0xFFu), (unsigned)((ip >> 8) & 0xFFu),
             (unsigned)((ip >> 16) & 0xFFu), (unsigned)(ip >> 24));
    return t;
}

#endif
