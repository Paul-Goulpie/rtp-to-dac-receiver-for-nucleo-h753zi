/*
 * Build-time defaults. Everything here can be changed at run time from the
 * debug shell, except the clocks.
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* --- Clocks (see board.c) --- */
#define CPU_HZ              384000000u
#define HCLK_HZ             192000000u
#define PCLK1_HZ            96000000u
#define TIM_APB1_HZ         192000000u

/* --- Audio --- */
#define AUDIO_CHANNELS      2u /* DAC channels, one RTP stream each */
#define AUDIO_FS_HZ         48000u
#define AUDIO_PERIOD_NOM    (TIM_APB1_HZ / AUDIO_FS_HZ) /* 4000, exact */
#define AUDIO_TICK_SAMPLES  12u                         /* 250 us control tick */
#define AUDIO_LATENCY       48u /* packet + margin + DAC, samples (1 ms) */
#define AUDIO_MARGIN_MIN    12u /* minimum arrival margin, samples (250 us) */
#define AUDIO_VOLUME        87u /* %, keeps the buffered DAC in its linear range */

#if (TIM_APB1_HZ % AUDIO_FS_HZ) != 0
#error "The timer clock must be a multiple of the sample rate"
#endif

/* --- Network --- */
#ifndef APP_HOSTNAME
#define APP_HOSTNAME        "rtp-dac"
#endif
#define RTP_DEFAULT_PORT(ch) (5004u + 2u * (ch)) /* ch: 0, 1 */

/* --- Web interface (make WEB=0 removes it) --- */
#ifndef WEB_ENABLED
#define WEB_ENABLED         1
#endif
#define WEB_PORT            80u

/* --- Debug console --- */
#define CONSOLE_BAUD        115200u

/* --- Interrupt priorities (0 = highest). FreeRTOS API allowed from 5. --- */
#define IRQ_PRIO_AUDIO      1u
#define IRQ_PRIO_ETH        6u
#define IRQ_PRIO_CLOCK_CAL  7u
#define IRQ_PRIO_CONSOLE    8u

/* --- Task priorities (configMAX_PRIORITIES = 8) --- */
#define TASK_PRIO_ETH_RX    6u
#define TASK_PRIO_TCPIP     5u
#define TASK_PRIO_NETMGR    2u
#define TASK_PRIO_SHELL     1u
#define TASK_PRIO_WEB       1u

#endif
