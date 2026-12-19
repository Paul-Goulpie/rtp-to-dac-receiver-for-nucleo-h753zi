#include "audio_out.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "app_config.h"
#include "board.h"
#include "clock_cal.h"
#include "evlog.h"
#include "opus_rx.h"
#include "prof.h"
#include "ptp.h"
#include "stm32h7xx_ll_dmamux.h"

#define TICK          AUDIO_TICK_SAMPLES
#define PATTERN_LEN   (2u * TICK)
#define WRITE_PART    120u /* samples */

/* Streams 0 to 3: one interrupt status register, at these bit positions */
#define FLAG_SHIFT(stream) ((const uint8_t[]){ 0, 6, 16, 22 }[stream])
#define FLAG_TC 0x20u
#define FLAG_HT 0x10u
#define FLAG_TE 0x08u

typedef struct {
    TIM_TypeDef            *tim;
    volatile uint32_t      *dhr;
    DMA_Stream_TypeDef     *ring_dma;
    DMA_Stream_TypeDef     *pattern_dma;
    DMAMUX_Channel_TypeDef *ring_mux;
    DMAMUX_Channel_TypeDef *pattern_mux;
    uint32_t                ring_request;
    uint32_t                pattern_request;
} hw_t;

static const hw_t s_hw[AUDIO_CHANNELS] = {
    { TIM6, &DAC1->DHR12L1, DMA1_Stream0, DMA1_Stream1, DMAMUX1_Channel0, DMAMUX1_Channel1,
      LL_DMAMUX1_REQ_DAC1_CH1, LL_DMAMUX1_REQ_TIM6_UP },
    { TIM7, &DAC1->DHR12L2, DMA1_Stream2, DMA1_Stream3, DMAMUX1_Channel2, DMAMUX1_Channel3,
      LL_DMAMUX1_REQ_DAC1_CH2, LL_DMAMUX1_REQ_TIM7_UP },
};

static uint16_t s_ring[AUDIO_CHANNELS][JB_SIZE] DMA_SECTION;
static jb_store_t s_store[AUDIO_CHANNELS] AXI_SECTION;
static uint16_t s_pattern[AUDIO_CHANNELS][PATTERN_LEN] DMA_SECTION;

static struct {
    jb_t     jb;
    uint32_t rd;       /* absolute read position, extended from NDTR */
    uint32_t cal_seen; /* last clock measurement applied */
    uint32_t volume;
    uint32_t media_offset;
    codec_t  codec;
} s_ch[AUDIO_CHANNELS];

/*
 * Mask the audio interrupts of both channels. The kernel ones above IRQ_PRIO_AUDIO are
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

/* Must run at least once per ring turn (341 ms), with the lock held. */
static inline uint32_t read_position(uint32_t ch)
{
    uint32_t index = (JB_SIZE - s_hw[ch].ring_dma->NDTR) & JB_MASK;
    s_ch[ch].rd += (index - s_ch[ch].rd) & JB_MASK;
    return s_ch[ch].rd;
}

static inline void fill_pattern(uint32_t ch, uint32_t half)
{
    uint16_t *dst = &s_pattern[ch][half * TICK];
    for (uint32_t i = 0; i < TICK; i++) {
        dst[i] = (uint16_t)(jb_next_period(&s_ch[ch].jb) - 1u);
    }
}

static void channel_init(uint32_t ch)
{
    const hw_t *hw = &s_hw[ch];

    jb_init(&s_ch[ch].jb, s_ring[ch], &s_store[ch], AUDIO_FS_HZ, AUDIO_PERIOD_NOM, TICK);
    jb_set_latency(&s_ch[ch].jb, AUDIO_LATENCY, AUDIO_MARGIN_MIN);
    audio_set_volume(ch, AUDIO_VOLUME);
    s_ch[ch].codec = ch == 0u ? AUDIO_CODEC1 : AUDIO_CODEC2;
    fill_pattern(ch, 0);
    fill_pattern(ch, 1);

    /* Sample timer. UG loads the first period; URS keeps it from raising UIF. */
    hw->tim->CR1  = TIM_CR1_ARPE | TIM_CR1_URS;
    hw->tim->PSC  = 0;
    hw->tim->ARR  = AUDIO_PERIOD_NOM - 1u;
    hw->tim->EGR  = TIM_EGR_UG;
    hw->tim->CR2  = TIM_CR2_MMS_1; /* TRGO on update */
    hw->tim->DIER = TIM_DIER_UDE;

    /*
     * The ring holds 16-bit offset binary; DHR12Lx keeps the 12 most
     * significant bits, so no conversion is needed.
     */
    hw->ring_mux->CCR  = hw->ring_request;
    hw->ring_dma->PAR  = (uint32_t)hw->dhr;
    hw->ring_dma->M0AR = (uint32_t)s_ring[ch];
    hw->ring_dma->NDTR = JB_SIZE;
    hw->ring_dma->CR   = DMA_SxCR_PL | DMA_SxCR_MSIZE_0 | DMA_SxCR_PSIZE_0 |
                         DMA_SxCR_MINC | DMA_SxCR_CIRC | DMA_SxCR_DIR_0 | DMA_SxCR_TEIE;

    hw->pattern_mux->CCR  = hw->pattern_request;
    hw->pattern_dma->PAR  = (uint32_t)&hw->tim->ARR;
    hw->pattern_dma->M0AR = (uint32_t)s_pattern[ch];
    hw->pattern_dma->NDTR = PATTERN_LEN;
    hw->pattern_dma->CR   = DMA_SxCR_PL | DMA_SxCR_MSIZE_0 | DMA_SxCR_PSIZE_0 |
                            DMA_SxCR_MINC | DMA_SxCR_CIRC | DMA_SxCR_DIR_0 |
                            DMA_SxCR_HTIE | DMA_SxCR_TCIE | DMA_SxCR_TEIE;
    *hw->dhr = JB_SILENCE;
}

void audio_init(void)
{
#if OPUS_ENABLED
    opus_rx_init();
#endif
    static const IRQn_Type irqs[] = { DMA1_Stream0_IRQn, DMA1_Stream1_IRQn, DMA1_Stream2_IRQn,
                                      DMA1_Stream3_IRQn, TIM6_DAC_IRQn };

    RCC->AHB1ENR |= RCC_AHB1ENR_DMA1EN;
    RCC->APB1LENR |= RCC_APB1LENR_DAC12EN | RCC_APB1LENR_TIM6EN | RCC_APB1LENR_TIM7EN;
    (void)RCC->APB1LENR;

    /* PA4, PA5: analog, no pull */
    GPIOA->MODER |= (3u << (4 * 2)) | (3u << (5 * 2));
    GPIOA->PUPDR &= ~((3u << (4 * 2)) | (3u << (5 * 2)));

    DAC1->MCR = 0; /* pins with output buffers */
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        channel_init(ch);
    }
    DMA1->LIFCR = 0x0F7D0F7Du;
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        s_hw[ch].ring_dma->CR |= DMA_SxCR_EN;
        s_hw[ch].pattern_dma->CR |= DMA_SxCR_EN;
    }

    /* Triggers: 5 = TIM6 TRGO, 6 = TIM7 TRGO */
    DAC1->CR  = (5u << DAC_CR_TSEL1_Pos) | DAC_CR_TEN1 | DAC_CR_DMAEN1 | DAC_CR_DMAUDRIE1 |
                (6u << DAC_CR_TSEL2_Pos) | DAC_CR_TEN2 | DAC_CR_DMAEN2 | DAC_CR_DMAUDRIE2;
    DAC1->CR |= DAC_CR_EN1 | DAC_CR_EN2;
    delay_us(10); /* buffer wake-up */

    for (uint32_t i = 0; i < sizeof(irqs) / sizeof(irqs[0]); i++) {
        NVIC_SetPriority(irqs[i], IRQ_PRIO_AUDIO);
        NVIC_EnableIRQ(irqs[i]);
    }
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        s_hw[ch].tim->CR1 |= TIM_CR1_CEN;
    }
}

/* Read and clear the flags of one DMA1 stream */
__attribute__((always_inline)) static inline uint32_t dma_flags(uint32_t stream)
{
    uint32_t flags = (DMA1->LISR >> FLAG_SHIFT(stream)) & 0x3Du;
    DMA1->LIFCR = flags << FLAG_SHIFT(stream); /* same positions in LISR and LIFCR */
    (void)DMA1->LISR;
    return flags;
}

/*
 * Control tick, every 12 samples. Inlined in each handler, so that the channel
 * is a constant. The handlers have the same priority: they never nest.
 */
__attribute__((always_inline)) static inline void tick(uint32_t ch)
{
    uint32_t t0    = cycles();
    uint32_t flags = dma_flags(2u * ch + 1u);

    if (flags & FLAG_TE) {
        ev_log_channel(EV_AUDIO_DMA_ERR, ch + 1u, flags, 0);
    }
    if (jb_tick(&s_ch[ch].jb, read_position(ch))) {
        ev_log_channel(EV_STREAM_TIMEOUT, ch + 1u, 0, 0);
    }
    uint32_t ticks;
    if (clock_cal_fetch(&s_ch[ch].cal_seen, &ticks)) {
        jb_set_period(&s_ch[ch].jb, (uint32_t)(((uint64_t)(AUDIO_PERIOD_NOM << 16) * ticks) /
                                               CLOCK_CAL_NOMINAL));
    }
    if (flags & FLAG_HT) {
        fill_pattern(ch, 0);
    }
    if (flags & FLAG_TC) {
        fill_pattern(ch, 1);
    }
    prof_add(PROF_AUDIO_TICK, cycles() - t0);
}

ITCM_CODE void DMA1_Stream1_IRQHandler(void)
{
    tick(0);
}

ITCM_CODE void DMA1_Stream3_IRQHandler(void)
{
    tick(1);
}

/* The ring streams only raise errors */
void DMA1_Stream0_IRQHandler(void)
{
    ev_log_channel(EV_AUDIO_DMA_ERR, 1, dma_flags(0), 0);
}

void DMA1_Stream2_IRQHandler(void)
{
    ev_log_channel(EV_AUDIO_DMA_ERR, 2, dma_flags(2), 0);
}

/* DAC DMA underrun: the request could not be served within one sample */
void TIM6_DAC_IRQHandler(void)
{
    static const uint32_t underrun[] = { DAC_SR_DMAUDR1, DAC_SR_DMAUDR2 };
    static const uint32_t enable[]   = { DAC_CR_DMAEN1, DAC_CR_DMAEN2 };
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        if (DAC1->SR & underrun[ch]) {
            DAC1->CR &= ~enable[ch];
            DAC1->SR = underrun[ch];
            DAC1->CR |= enable[ch];
            ev_log_channel(EV_AUDIO_DMA_ERR, ch + 1u, 0, underrun[ch]);
        }
    }
}

void audio_rx(uint32_t ch, const rtp_packet_t *pkt)
{
    jb_t    *jb  = &s_ch[ch].jb;
#if OPUS_ENABLED
    /* The codec may change before the lock: then this one is simply ignored */
    uint32_t samples = s_ch[ch].codec == CODEC_OPUS
                           ? opus_stream_samples(pkt->payload, pkt->payload_len) : 0u;
    bool     push = false, in_order = false;
#endif
    uint32_t key = audio_lock();

    /* Coherent sample index, phase within the sample and media clock */
    uint32_t          rd, cnt;
    const jb_media_t *media = NULL;
#if PTP_ENABLED
    jb_media_t now;
#endif
    do {
        rd  = read_position(ch);
        cnt = s_hw[ch].tim->CNT;
#if PTP_ENABLED
        media = ptp_media_clock(&now.ts, &now.frac) ? &now : NULL;
#endif
    } while (read_position(ch) != rd);
#if PTP_ENABLED
    now.ts += s_ch[ch].media_offset;
#endif

    bool     was_active  = jb->active;
    bool     was_media   = was_active && jb->on_media;
    uint32_t was_resyncs = jb->stats.resyncs;
    float    was_margin  = jb->margin_f;
    float frac = (float)cnt * (1.0f / (float)AUDIO_PERIOD_NOM);
#if OPUS_ENABLED
    if (s_ch[ch].codec == CODEC_OPUS) {
        push = jb_arrival(jb, pkt, samples, opus_stream_time(samples, CPU_MHZ), rd, frac, media,
                          &in_order);
    } else
#endif
    {
        jb_rx(jb, pkt, rd, frac, media);
    }
    bool        started = !was_active && s_ch[ch].jb.active;
    bool        resync  = jb->stats.resyncs != was_resyncs;
    jb_resync_t reason  = jb->resync_last;
    uint32_t    len     = jb->packet_len;
    bool        on_media = jb->on_media;

    audio_unlock(key);

#if OPUS_ENABLED
    if (push) {
        /* The continuity of the timestamps is broken */
        if (started || (resync && (reason == JB_RESYNC_SSRC || reason == JB_RESYNC_TS_JUMP ||
                                   reason == JB_RESYNC_LATE))) {
            opus_rx_restart(ch);
        }
        opus_rx_push(ch, pkt, samples, in_order);
    }
#endif

    if (started) {
        ev_log_channel(EV_STREAM_START, ch + 1u, pkt->ssrc, len);
    } else if (resync) {
        ev_log_channel(EV_RESYNC, ch + 1u, (uint32_t)reason, (uint32_t)(int32_t)was_margin);
    }
    if (on_media != was_media) {
        ev_log_channel(on_media ? EV_CLOCK_PTP : EV_CLOCK_ADAPTIVE, ch + 1u, 0, 0);
    }
}

int32_t audio_time_left(uint32_t ch, uint32_t ts)
{
    uint32_t key  = audio_lock();
    int32_t  left = jb_time_left(&s_ch[ch].jb, ts, read_position(ch));
    audio_unlock(key);
    return left;
}

void audio_write(uint32_t ch, uint32_t ts, const int16_t *pcm, uint32_t n, bool synthetic,
                 bool in_order)
{
    bool written = false;
    /* In short parts: the audio interrupts wait in the meantime */
    for (uint32_t at = 0; at < n; at += WRITE_PART) {
        uint32_t part = n - at < WRITE_PART ? n - at : WRITE_PART;
        uint32_t key  = audio_lock();
        written |= jb_write(&s_ch[ch].jb, ts + at, pcm + at, part, synthetic, read_position(ch));
        audio_unlock(key);
    }
    if (written && !in_order) {
        uint32_t key = audio_lock();
        jb_found(&s_ch[ch].jb);
        audio_unlock(key);
    }
}

bool audio_set_codec(uint32_t ch, codec_t codec)
{
    if (codec == CODEC_OPUS && !OPUS_ENABLED) {
        return false;
    }
    if (codec != s_ch[ch].codec) {
        uint32_t key = audio_lock();
        s_ch[ch].codec = codec;
        jb_stop(&s_ch[ch].jb);
        audio_unlock(key);
    }
    return true;
}

codec_t audio_get_codec(uint32_t ch)
{
    return s_ch[ch].codec;
}

static const char *const s_codecs[] = { "l16", "opus" };

const char *audio_codec_name(codec_t codec)
{
    return s_codecs[codec];
}

bool audio_codec_parse(const char *name, codec_t *codec)
{
    for (uint32_t i = 0; i < sizeof(s_codecs) / sizeof(s_codecs[0]); i++) {
        if (strcmp(name, s_codecs[i]) == 0) {
            *codec = (codec_t)i;
            return true;
        }
    }
    return false;
}

void audio_set_media_offset(uint32_t ch, uint32_t offset)
{
    uint32_t key = audio_lock();
    s_ch[ch].media_offset = offset;
    jb_realign(&s_ch[ch].jb);
    audio_unlock(key);
}

uint32_t audio_get_media_offset(uint32_t ch)
{
    return s_ch[ch].media_offset;
}

void audio_set_latency(uint32_t ch, uint32_t latency, uint32_t margin_min)
{
    uint32_t key = audio_lock();
    jb_set_latency(&s_ch[ch].jb, latency, margin_min);
    audio_unlock(key);
}

void audio_set_volume(uint32_t ch, uint32_t percent)
{
    s_ch[ch].volume = percent > 100u ? 100u : percent;
    s_ch[ch].jb.gain_q15 = (int32_t)(s_ch[ch].volume * 32767u / 100u);
}

uint32_t audio_get_volume(uint32_t ch)
{
    return s_ch[ch].volume;
}

void audio_set_tone(uint32_t ch, uint32_t freq_hz)
{
    uint32_t key = audio_lock();
    jb_set_tone(&s_ch[ch].jb, freq_hz);
    audio_unlock(key);
}

void audio_get(uint32_t ch, jb_snapshot_t *out, bool reset_extrema)
{
    uint32_t key = audio_lock();
    jb_snapshot(&s_ch[ch].jb, out, reset_extrema);
    audio_unlock(key);
}

void audio_reset_stats(void)
{
    uint32_t key = audio_lock();
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        jb_reset_stats(&s_ch[ch].jb);
    }
    audio_unlock(key);
#if OPUS_ENABLED
    opus_rx_reset_stats();
#endif
}

uint32_t audio_read_position(uint32_t ch)
{
    uint32_t key = audio_lock();
    uint32_t rd  = read_position(ch);
    audio_unlock(key);
    return rd;
}

bool audio_capture(uint32_t ch, int16_t *out, uint8_t *concealed, uint32_t n)
{
    uint32_t pos = audio_read_position(ch);
    for (uint32_t done = 0; done < n;) {
        vTaskDelay(pdMS_TO_TICKS(4)); /* 192 samples, the history holds 8191 */
        uint32_t from = pos;
        uint32_t got  = jb_history(&s_ch[ch].jb, audio_read_position(ch), &pos, out + done,
                                   concealed + done, n - done);
        /* Not locked, so check afterwards that nothing was overwritten */
        if (pos - got != from || audio_read_position(ch) - from > JB_HISTORY) {
            return false;
        }
        done += got;
    }
    return true;
}

void audio_ring_map(uint32_t ch, char *out, uint32_t len, uint32_t samples_per_char)
{
    uint32_t key = audio_lock();
    uint32_t pos = read_position(ch) + JB_GUARD;
    for (uint32_t c = 0; c < len; c++) {
        uint32_t real = 0, fill = 0;
        for (uint32_t i = 0; i < samples_per_char; i++, pos++) {
            uint32_t kind = s_ch[ch].jb.cell[pos & JB_MASK] & 3u;
            real += kind == 1u;
            fill += kind >= 2u;
        }
        out[c] = real == samples_per_char ? '#' : (real != 0u ? '+' : (fill != 0u ? '~' : '.'));
    }
    out[len] = '\0';
    audio_unlock(key);
}
