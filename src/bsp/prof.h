/*
 * Execution time statistics of the processing stages, in CPU cycles.
 * Each stage has a single writer at a time.
 */
#ifndef PROF_H
#define PROF_H

#include <stdint.h>

typedef enum {
    PROF_IRQ_TO_TASK, /* ETH interrupt -> eth_rx task running */
    PROF_STACK,       /* eth_rx task running -> RTP callback (lwIP) */
    PROF_JITTER_BUF,  /* RTP parsing and ring write */
    PROF_AUDIO_TICK,  /* 250 us control interrupt */
    PROF_DECODE,      /* one Opus packet, interruptions included */
    PROF_HIDE,        /* one missing Opus packet, same */
    PROF_WEB_SEND,    /* web server sending, with the lwIP core lock held */
    PROF_COUNT
} prof_stage_t;

typedef struct {
    uint32_t last;
    uint32_t max;
    uint32_t avg_q4; /* exponential average, 1/64 */
    uint32_t count;
} prof_stat_t;

extern prof_stat_t g_prof[PROF_COUNT];

static inline void prof_add(prof_stage_t stage, uint32_t cyc)
{
    prof_stat_t *p = &g_prof[stage];
    p->last = cyc;
    if (cyc > p->max) {
        p->max = cyc;
    }
    if (p->count++ == 0u) {
        p->avg_q4 = cyc << 4;
    } else {
        p->avg_q4 = (uint32_t)((int32_t)p->avg_q4 +
                               ((int32_t)(cyc << 4) - (int32_t)p->avg_q4) / 64);
    }
}

#endif
