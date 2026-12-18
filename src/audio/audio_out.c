#include "audio_out.h"

#include "FreeRTOS.h"
#include "task.h"

#include "app_config.h"
#include "board.h"
#include "clock_cal.h"
#include "evlog.h"
#include "prof.h"
#include "stm32h7xx_ll_dmamux.h"

#define TICK          AUDIO_TICK_SAMPLES
#define PATTERN_LEN   (2u * TICK)

static uint16_t s_ring[JB_SIZE] DMA_SECTION;
static uint16_t s_pattern[PATTERN_LEN] DMA_SECTION;

static jb_t     s_jb;
static uint32_t s_rd; /* absolute read position, extended from NDTR */
static uint32_t s_volume = AUDIO_VOLUME;

/*
 * Mask the audio interrupt only. The kernel ones above IRQ_PRIO_AUDIO are
 * masked too, which also prevents preemption: the critical sections are a few
 * microseconds long.
 */
static inline uint32_t audio_lock(void)
{
    uint32_t basepri = __get_BASEPRI();
    __set_BASEPRI(IRQ_PRIO_AUDIO << (8u - __NVIC_PRIO_BITS));
    __DSB();
    __ISB();
    return basepri;
}

static inline void audio_unlock(uint32_t basepri)
{
    __set_BASEPRI(basepri);
}

/* Must run at least once per ring turn (21 ms), with the lock held. */
static inline uint32_t read_position(void)
{
    uint32_t index = (JB_SIZE - DMA1_Stream0->NDTR) & JB_MASK;
    s_rd += (index - s_rd) & JB_MASK;
    return s_rd;
}

static void fill_pattern(uint16_t *dst)
{
    for (uint32_t i = 0; i < TICK; i++) {
        dst[i] = (uint16_t)(jb_next_period(&s_jb) - 1u);
    }
}

void audio_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA1EN;
    RCC->APB1LENR |= RCC_APB1LENR_DAC12EN | RCC_APB1LENR_TIM6EN;
    (void)RCC->APB1LENR;

    jb_init(&s_jb, s_ring, AUDIO_FS_HZ, AUDIO_PERIOD_NOM, TICK);
    jb_set_latency(&s_jb, AUDIO_LATENCY, AUDIO_MARGIN_MIN);
    audio_set_volume(AUDIO_VOLUME);
    fill_pattern(&s_pattern[0]);
    fill_pattern(&s_pattern[TICK]);

    /* PA4: analog, no pull */
    GPIOA->MODER |= 3u << (4 * 2);
    GPIOA->PUPDR &= ~(3u << (4 * 2));

    /* Sample timer. UG loads the first period; URS keeps it from raising UIF. */
    TIM6->CR1  = TIM_CR1_ARPE | TIM_CR1_URS;
    TIM6->PSC  = 0;
    TIM6->ARR  = AUDIO_PERIOD_NOM - 1u;
    TIM6->EGR  = TIM_EGR_UG;
    TIM6->CR2  = TIM_CR2_MMS_1; /* TRGO on update */
    TIM6->DIER = TIM_DIER_UDE;

    /*
     * The ring holds 16-bit offset binary; DHR12L1 keeps the 12 most
     * significant bits, so no conversion is needed.
     */
    DMAMUX1_Channel0->CCR = LL_DMAMUX1_REQ_DAC1_CH1;
    DMA1_Stream0->PAR  = (uint32_t)&DAC1->DHR12L1;
    DMA1_Stream0->M0AR = (uint32_t)s_ring;
    DMA1_Stream0->NDTR = JB_SIZE;
    DMA1_Stream0->CR   = DMA_SxCR_PL | DMA_SxCR_MSIZE_0 | DMA_SxCR_PSIZE_0 |
                         DMA_SxCR_MINC | DMA_SxCR_CIRC | DMA_SxCR_DIR_0 | DMA_SxCR_TEIE;

    DMAMUX1_Channel1->CCR = LL_DMAMUX1_REQ_TIM6_UP;
    DMA1_Stream1->PAR  = (uint32_t)&TIM6->ARR;
    DMA1_Stream1->M0AR = (uint32_t)s_pattern;
    DMA1_Stream1->NDTR = PATTERN_LEN;
    DMA1_Stream1->CR   = DMA_SxCR_PL | DMA_SxCR_MSIZE_0 | DMA_SxCR_PSIZE_0 |
                         DMA_SxCR_MINC | DMA_SxCR_CIRC | DMA_SxCR_DIR_0 |
                         DMA_SxCR_HTIE | DMA_SxCR_TCIE | DMA_SxCR_TEIE;
    DMA1->LIFCR = 0x0F7D0F7Du;
    DMA1_Stream0->CR |= DMA_SxCR_EN;
    DMA1_Stream1->CR |= DMA_SxCR_EN;

    /* DAC channel 1: pin with output buffer, trigger 5 = TIM6 TRGO */
    DAC1->MCR     = 0;
    DAC1->DHR12L1 = JB_SILENCE;
    DAC1->CR      = (5u << DAC_CR_TSEL1_Pos) | DAC_CR_TEN1 | DAC_CR_DMAEN1 | DAC_CR_DMAUDRIE1;
    DAC1->CR     |= DAC_CR_EN1;
    delay_us(10); /* buffer wake-up */

    NVIC_SetPriority(DMA1_Stream0_IRQn, IRQ_PRIO_AUDIO);
    NVIC_SetPriority(DMA1_Stream1_IRQn, IRQ_PRIO_AUDIO);
    NVIC_SetPriority(TIM6_DAC_IRQn, IRQ_PRIO_AUDIO);
    NVIC_EnableIRQ(DMA1_Stream0_IRQn);
    NVIC_EnableIRQ(DMA1_Stream1_IRQn);
    NVIC_EnableIRQ(TIM6_DAC_IRQn);

    TIM6->CR1 |= TIM_CR1_CEN;
}

/* Control tick, every 12 samples */
ITCM_CODE void DMA1_Stream1_IRQHandler(void)
{
    uint32_t t0    = cycles();
    uint32_t flags = DMA1->LISR & (DMA_LISR_HTIF1 | DMA_LISR_TCIF1 | DMA_LISR_TEIF1);
    DMA1->LIFCR = flags; /* same bit positions in LISR and LIFCR */
    (void)DMA1->LISR;

    if (flags & DMA_LISR_TEIF1) {
        ev_log(EV_AUDIO_DMA_ERR, flags, 0);
    }
    if (jb_tick(&s_jb, read_position())) {
        ev_log(EV_STREAM_TIMEOUT, 0, 0);
    }
    uint32_t ticks;
    if (clock_cal_fetch(&ticks)) {
        jb_set_period(&s_jb, (uint32_t)(((uint64_t)(AUDIO_PERIOD_NOM << 16) * ticks) /
                                        CLOCK_CAL_NOMINAL));
    }
    if (flags & DMA_LISR_HTIF1) {
        fill_pattern(&s_pattern[0]);
    }
    if (flags & DMA_LISR_TCIF1) {
        fill_pattern(&s_pattern[TICK]);
    }
    prof_add(PROF_AUDIO_TICK, cycles() - t0);
}

void DMA1_Stream0_IRQHandler(void)
{
    uint32_t flags = DMA1->LISR & DMA_LISR_TEIF0;
    DMA1->LIFCR = flags;
    ev_log(EV_AUDIO_DMA_ERR, flags, 0);
}

/* DAC DMA underrun: the request could not be served within one sample */
void TIM6_DAC_IRQHandler(void)
{
    if (DAC1->SR & DAC_SR_DMAUDR1) {
        DAC1->CR &= ~DAC_CR_DMAEN1;
        DAC1->SR = DAC_SR_DMAUDR1;
        DAC1->CR |= DAC_CR_DMAEN1;
        ev_log(EV_AUDIO_DMA_ERR, 0, DAC_SR_DMAUDR1);
    }
}

void audio_rx(const rtp_packet_t *pkt)
{
    uint32_t key = audio_lock();

    /* Coherent sample index and phase within the sample */
    uint32_t rd, cnt;
    do {
        rd  = read_position();
        cnt = TIM6->CNT;
    } while (read_position() != rd);

    bool     was_active  = s_jb.active;
    uint32_t was_resyncs = s_jb.stats.resyncs;
    float    was_margin  = s_jb.margin_f;
    jb_rx(&s_jb, pkt, rd, (float)cnt * (1.0f / (float)AUDIO_PERIOD_NOM));
    bool        started = !was_active && s_jb.active;
    bool        resync  = s_jb.stats.resyncs != was_resyncs;
    jb_resync_t reason  = s_jb.resync_last;
    uint32_t    len     = s_jb.packet_len;

    audio_unlock(key);

    if (started) {
        ev_log(EV_STREAM_START, pkt->ssrc, len);
    } else if (resync) {
        ev_log(EV_RESYNC, (uint32_t)reason, (uint32_t)(int32_t)was_margin);
    }
}

void audio_set_latency(uint32_t latency, uint32_t margin_min)
{
    uint32_t key = audio_lock();
    jb_set_latency(&s_jb, latency, margin_min);
    audio_unlock(key);
}

void audio_set_volume(uint32_t percent)
{
    s_volume = percent > 100u ? 100u : percent;
    s_jb.gain_q15 = (int32_t)(s_volume * 32767u / 100u);
}

uint32_t audio_get_volume(void)
{
    return s_volume;
}

void audio_set_tone(uint32_t freq_hz)
{
    uint32_t key = audio_lock();
    jb_set_tone(&s_jb, freq_hz);
    audio_unlock(key);
}

void audio_get(jb_snapshot_t *out, bool reset_extrema)
{
    uint32_t key = audio_lock();
    jb_snapshot(&s_jb, out, reset_extrema);
    audio_unlock(key);
}

void audio_reset_stats(void)
{
    uint32_t key = audio_lock();
    jb_reset_stats(&s_jb);
    audio_unlock(key);
}

uint32_t audio_read_position(void)
{
    uint32_t key = audio_lock();
    uint32_t rd  = read_position();
    audio_unlock(key);
    return rd;
}

bool audio_capture(int16_t *out, uint8_t *concealed, uint32_t n)
{
    uint32_t pos = audio_read_position();
    for (uint32_t done = 0; done < n;) {
        vTaskDelay(pdMS_TO_TICKS(4)); /* 192 samples, the history holds 511 */
        uint32_t from = pos;
        uint32_t got  = jb_history(&s_jb, audio_read_position(), &pos, out + done, concealed + done, n - done);
        /* Not locked, so check afterwards that nothing was overwritten */
        if (pos - got != from || audio_read_position() - from > JB_HISTORY) {
            return false;
        }
        done += got;
    }
    return true;
}

void audio_ring_map(char *out, uint32_t len, uint32_t samples_per_char)
{
    uint32_t key = audio_lock();
    uint32_t pos = read_position() + JB_GUARD;
    for (uint32_t c = 0; c < len; c++) {
        uint32_t real = 0, fill = 0;
        for (uint32_t i = 0; i < samples_per_char; i++, pos++) {
            uint32_t kind = s_jb.cell[pos & JB_MASK] & 3u;
            real += kind == 1u;
            fill += kind == 2u;
        }
        out[c] = real == samples_per_char ? '#' : (real != 0u ? '+' : (fill != 0u ? '~' : '.'));
    }
    out[len] = '\0';
    audio_unlock(key);
}
