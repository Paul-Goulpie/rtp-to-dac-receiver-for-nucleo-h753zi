#include "ptp_clock.h"

#include "FreeRTOS.h"
#include "task.h"

#include "app_config.h"
#include "board.h"
#include "clock_cal.h"

/*
 * The counter adds INCREMENT_NS each time a 32-bit accumulator overflows; the
 * addend is thus the rate, in steps of 0.3 ppb.
 */
#define INCREMENT_NS   8u
#define ADDEND_NOMINAL ((uint32_t)(((1000000000ull / INCREMENT_NS) << 32) / HCLK_HZ))

static volatile bool     s_running;
static volatile int32_t  s_ppb;
static volatile uint32_t s_ticks; /* last window */

/* The register interface takes the new value within a few clock cycles */
static void wait_clear(uint32_t bits)
{
    for (uint32_t i = 0; (ETH->MACTSCR & bits) != 0u && i < 1000u; i++) { }
}

void ptp_clock_window(uint32_t ticks)
{
    s_ticks = ticks;
    if (!s_running) {
        return;
    }
    uint64_t addend = (uint64_t)ADDEND_NOMINAL * CLOCK_CAL_NOMINAL / ticks;
    addend = (uint64_t)((int64_t)addend + (int64_t)addend * s_ppb / 1000000000);
    ETH->MACTSAR = (uint32_t)addend;
    ETH->MACTSCR |= ETH_MACTSCR_TSADDREG;
    wait_clear(ETH_MACTSCR_TSADDREG);
}

static void set_time(uint32_t sec, uint32_t ns)
{
    ETH->MACSTSUR = sec;
    ETH->MACSTNUR = ns;
    ETH->MACTSCR |= ETH_MACTSCR_TSINIT;
    wait_clear(ETH_MACTSCR_TSINIT);
}

void ptp_clock_start(void)
{
    if (s_running) {
        return;
    }
    s_ppb = 0;
    /* Digital rollover (1 ns units), fine update, only PTPv2 event messages over UDP */
    ETH->MACTSCR = ETH_MACTSCR_TSENA | ETH_MACTSCR_TSCFUPDT | ETH_MACTSCR_TSCTRLSSR |
                   ETH_MACTSCR_TSVER2ENA | ETH_MACTSCR_TSIPV4ENA | ETH_MACTSCR_TSEVNTENA;
    ETH->MACSSIR = INCREMENT_NS << ETH_MACMACSSIR_SSINC_Pos;
    taskENTER_CRITICAL();
    set_time(0, 0);
    s_running = true;
    ptp_clock_window(s_ticks != 0u ? s_ticks : CLOCK_CAL_NOMINAL);
    taskEXIT_CRITICAL();
}

void ptp_clock_stop(void)
{
    s_running = false;
    ETH->MACTSCR = 0;
}

void ptp_clock_read(uint32_t *sec, uint32_t *ns)
{
    uint32_t s;
    do {
        s   = ETH->MACSTSR;
        *ns = ETH->MACSTNR;
    } while (ETH->MACSTSR != s);
    *sec = s;
}

/* Loses the few hundred ns it takes; the servo corrects them. */
static void step(int64_t delta_ns)
{
    uint32_t sec, ns;
    taskENTER_CRITICAL();
    ptp_clock_read(&sec, &ns);
    int64_t t = (int64_t)sec * 1000000000LL + (int64_t)ns + delta_ns;
    if (t < 0) {
        t = 0;
    }
    set_time((uint32_t)(t / 1000000000LL), (uint32_t)(t % 1000000000LL));
    taskEXIT_CRITICAL();
}

static void rate(int32_t ppb)
{
    s_ppb = ppb; /* applied by the next window, within 4 ms */
}

const ptp_clock_ops_t ptp_clock_ops = { .step = step, .rate = rate };
