/*
 * Build-time defaults. Everything here can be changed at run time from the
 * debug shell, except the clocks.
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* --- Clocks (see board.c) --- */
#ifndef CPU_MHZ
#define CPU_MHZ             480u /* or 384, see the Makefile */
#endif
#if CPU_MHZ != 480 && CPU_MHZ != 384
#error "CPU_MHZ must be 480 or 384"
#endif
#define CPU_HZ              (CPU_MHZ * 1000000u)
#define HCLK_HZ             (CPU_HZ / 2u)
#define PCLK1_HZ            (CPU_HZ / 4u)
#define TIM_APB1_HZ         (CPU_HZ / 2u)

/* --- Audio --- */
#define AUDIO_CHANNELS      2u /* DAC channels, one RTP stream each */
#define AUDIO_FS_HZ         48000u
#define AUDIO_PERIOD_NOM    (TIM_APB1_HZ / AUDIO_FS_HZ) /* 5000 or 4000, exact */
#define AUDIO_TICK_SAMPLES  12u                         /* 250 us control tick */
#define AUDIO_LATENCY       48u /* packet + margin + DAC, samples (1 ms) */
#define AUDIO_MARGIN_MIN    12u /* minimum arrival margin, samples (250 us) */
#ifndef OPUS_ENABLED
#define OPUS_ENABLED        1   /* make OPUS=0 removes it */
#endif
#ifndef AUDIO_CODEC1 /* at power-up: CODEC_L16 or CODEC_OPUS */
#define AUDIO_CODEC1        CODEC_L16
#endif
#ifndef AUDIO_CODEC2
#define AUDIO_CODEC2        CODEC_L16
#endif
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

/* --- PTP slave (make PTP=0 removes it, make PTP_START=1 starts it at power-up) --- */
#ifndef PTP_ENABLED
#define PTP_ENABLED         1
#endif
#ifndef PTP_START
#define PTP_START           0
#endif

/* --- Debug console --- */
#define CONSOLE_BAUD        115200u

/* --- Interrupt priorities (0 = highest). FreeRTOS API allowed from 5. --- */
#define IRQ_PRIO_AUDIO      1u
#define IRQ_PRIO_ETH        6u
#define IRQ_PRIO_CLOCK_CAL  7u
#define IRQ_PRIO_DECODE     7u
#define IRQ_PRIO_CONSOLE    8u

/* --- Task priorities (configMAX_PRIORITIES = 8) --- */
#define TASK_PRIO_ETH_RX    6u
#define TASK_PRIO_TCPIP     5u
#define TASK_PRIO_DECODE    4u /* down to 2 for long Opus frames */
#define TASK_PRIO_NETMGR    2u
#define TASK_PRIO_SHELL     1u
#define TASK_PRIO_WEB       1u

#endif
