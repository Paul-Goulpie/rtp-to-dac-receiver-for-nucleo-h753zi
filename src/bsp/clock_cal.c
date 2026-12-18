#include "clock_cal.h"

#include "board.h"
#include "ptp_clock.h"

#define ERROR_MAX (CLOCK_CAL_NOMINAL / 25u) /* 4 %: beyond, the LSE is suspect */

#if TIM_APB1_HZ % (32768u / (CLOCK_CAL_CAPTURES * CLOCK_CAL_EDGES)) != 0
#error "A window must be a whole number of timer ticks"
#endif
/* Captures are 16-bit: the longest interval must not wrap */
#if (CLOCK_CAL_NOMINAL + CLOCK_CAL_NOMINAL / 25u) / CLOCK_CAL_CAPTURES > 65535
#error "Too many timer ticks per capture"
#endif

static volatile uint32_t s_ticks;   /* last valid window */
static volatile uint32_t s_windows; /* incremented after s_ticks is written */
static volatile int32_t  s_avg_q8;  /* averaged error, ticks per window, Q8 */

void clock_cal_init(void)
{
    PWR->CR1 |= PWR_CR1_DBP; /* backup domain write access */
    while ((PWR->CR1 & PWR_CR1_DBP) == 0u) { }
    RCC->BDCR |= RCC_BDCR_LSEON;
    RCC->APB2ENR |= RCC_APB2ENR_TIM16EN;
    (void)RCC->APB2ENR;
}

bool clock_cal_poll(void)
{
    if (TIM16->CR1 & TIM_CR1_CEN) {
        return true;
    }
    if ((RCC->BDCR & RCC_BDCR_LSERDY) == 0u) {
        return false;
    }
    TIM16->TISEL = TIM_TISEL_TI1SEL_1; /* TI1 = LSE */
    TIM16->PSC   = 0;
    TIM16->ARR   = 0xFFFFu;
    TIM16->CCMR1 = TIM_CCMR1_CC1S_0 | TIM_CCMR1_IC1PSC; /* every 8th edge */
    TIM16->CCER  = TIM_CCER_CC1E;
    TIM16->DIER  = TIM_DIER_CC1IE;
    TIM16->EGR   = TIM_EGR_UG;
    TIM16->SR    = 0;
    NVIC_SetPriority(TIM16_IRQn, IRQ_PRIO_CLOCK_CAL);
    NVIC_EnableIRQ(TIM16_IRQn);
    TIM16->CR1   = TIM_CR1_CEN;
    return true;
}

/* 4096 Hz. The date is latched by hardware: the latency does not matter. */
void TIM16_IRQHandler(void)
{
    static uint16_t prev;
    static uint32_t sum, count;
    static bool     primed;

    uint32_t sr  = TIM16->SR;
    uint16_t now = (uint16_t)TIM16->CCR1; /* clears CC1IF */
    if (sr & TIM_SR_CC1OF) { /* a capture was missed: start again */
        TIM16->SR = ~TIM_SR_CC1OF;
        primed = false;
    }
    if (!primed) {
        primed = true;
        sum    = 0;
        count  = 0;
    } else {
        sum += (uint16_t)(now - prev);
        if (++count == CLOCK_CAL_CAPTURES) {
            int32_t err = (int32_t)(sum - CLOCK_CAL_NOMINAL);
            if (err < (int32_t)ERROR_MAX && err > -(int32_t)ERROR_MAX) {
                s_avg_q8 = s_windows == 0u ? err * 256 : s_avg_q8 + (err * 256 - s_avg_q8) / 64;
                s_ticks  = sum;
                s_windows++;
#if PTP_ENABLED
                ptp_clock_window(sum);
#endif
            }
            sum   = 0;
            count = 0;
        }
    }
    prev = now;
}

ITCM_CODE bool clock_cal_fetch(uint32_t *seen, uint32_t *ticks)
{
    if (*seen == s_windows) {
        return false;
    }
    *seen  = s_windows;
    *ticks = s_ticks;
    return true;
}

float clock_cal_ppm(void)
{
    return (float)s_avg_q8 * (1e6f / 256.0f / (float)CLOCK_CAL_NOMINAL);
}

uint32_t clock_cal_windows(void)
{
    return s_windows;
}
