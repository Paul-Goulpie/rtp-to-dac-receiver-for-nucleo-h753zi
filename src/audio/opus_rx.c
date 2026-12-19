#include "opus_rx.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "app_config.h"
#include "audio_out.h"
#include "board.h"
#include "prof.h"

/*
 * Measured on the board: 10 KB for mono streams, 15.9 KB for stereo ones, 16.4 KB at
 * most with random packets.
 */
#define STACK_WORDS (24u * 1024u / sizeof(StackType_t))

static opus_stream_t s_stream[AUDIO_CHANNELS] AXI_SECTION;
static StackType_t   s_stack[AUDIO_CHANNELS][STACK_WORDS] AXI_SECTION;
static StaticTask_t  s_tcb[AUDIO_CHANNELS];
static TaskHandle_t  s_task[AUDIO_CHANNELS];

/*
 * Wake-up with a precision of 1 us, from the compare channels of TIM5: a missing
 * packet is given all the time it can have, and the FreeRTOS tick lasts 1 ms.
 */
static void wait_us(uint32_t ch, uint32_t us)
{
    volatile uint32_t *ccr = ch == 0u ? &TIM5->CCR1 : &TIM5->CCR2;
    const uint32_t flag = TIM_SR_CC1IF << ch;
    const uint32_t at   = TIM5->CNT + us;

    *ccr = at;
    TIM5->SR = ~flag;
    taskENTER_CRITICAL();
    TIM5->DIER |= flag; /* same positions in SR, DIER and EGR */
    taskEXIT_CRITICAL();
    if ((int32_t)(at - TIM5->CNT) <= 0) {
        TIM5->EGR = flag; /* already over */
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY); /* or a new packet */
}

void TIM5_IRQHandler(void)
{
    BaseType_t woken = pdFALSE;
    uint32_t   flags = TIM5->SR & TIM5->DIER;
    TIM5->DIER &= ~flags;
    TIM5->SR = ~flags;
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        if (flags & (TIM_SR_CC1IF << ch)) {
            vTaskNotifyGiveFromISR(s_task[ch], &woken);
        }
    }
    portYIELD_FROM_ISR(woken);
}

/* Short frames first: they cannot wait for the end of a long one */
static UBaseType_t priority(uint32_t samples)
{
    return samples <= 240u ? TASK_PRIO_DECODE : samples <= 960u ? TASK_PRIO_DECODE - 1u
                                                                : TASK_PRIO_DECODE - 2u;
}

static void decode_task(void *arg)
{
    const uint32_t ch = (uint32_t)(uintptr_t)arg;
    opus_stream_t *s  = &s_stream[ch];
    uint32_t frame = 0;

    for (;;) {
        opus_out_t out;
        int32_t  left = audio_time_left(ch, s->next) - (int32_t)opus_stream_time(s->frame, CPU_MHZ);
        uint32_t t0   = cycles();
        switch (opus_stream_step(s, left <= 0, &out)) {
        case OPUS_OUT:
            /* Interruptions included */
            prof_add(out.synthetic ? PROF_HIDE : PROF_DECODE, cycles() - t0);
            audio_write(ch, out.ts, s->pcm, out.n, out.synthetic, out.in_order);
            if (s->frame != frame) {
                frame = s->frame;
                vTaskPrioritySet(NULL, priority(frame));
            }
            break;
        case OPUS_WAIT:
            wait_us(ch, left <= 0 ? 1u : (uint32_t)left * 125u / 6u);
            break;
        case OPUS_IDLE:
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            break;
        }
    }
}

void opus_rx_init(void)
{
    static const char *const names[AUDIO_CHANNELS] = { "opus1", "opus2" };
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        configASSERT(opus_stream_init(&s_stream[ch]));
        s_task[ch] = xTaskCreateStatic(decode_task, names[ch], STACK_WORDS, (void *)(uintptr_t)ch,
                                       TASK_PRIO_DECODE, s_stack[ch], &s_tcb[ch]);
    }
    NVIC_SetPriority(TIM5_IRQn, IRQ_PRIO_DECODE);
    NVIC_EnableIRQ(TIM5_IRQn);
}

void opus_rx_push(uint32_t ch, const rtp_packet_t *pkt, uint32_t samples, bool in_order)
{
    if (opus_stream_push(&s_stream[ch], pkt, samples, in_order)) {
        xTaskNotifyGive(s_task[ch]);
    }
}

void opus_rx_restart(uint32_t ch)
{
    opus_stream_restart(&s_stream[ch]);
}

void opus_rx_get(uint32_t ch, opus_stats_t *out)
{
    *out = s_stream[ch].stats;
}

void opus_rx_reset_stats(void)
{
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        memset(&s_stream[ch].stats, 0, sizeof(s_stream[ch].stats));
    }
}
