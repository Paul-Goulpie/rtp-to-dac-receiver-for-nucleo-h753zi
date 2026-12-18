/*
 * DAC output and sample clock.
 *
 *   TIM6 update --TRGO--> DAC1 ch1 (PA4) --request--> DMA1 S0: ring  -> DAC
 *              \--request-----------------------> DMA1 S1: pattern -> TIM6 ARR
 *
 * The second stream rewrites the timer period at every sample, so the
 * sigma-delta runs at 48 kHz without any interrupt per sample. Its half and
 * full transfer interrupts are the 250 us control tick.
 */
#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H

#include <stdbool.h>
#include <stdint.h>

#include "jitter_buffer.h"

void audio_init(void);

/* Task context. Called for each RTP packet. */
void audio_rx(const rtp_packet_t *pkt);

void audio_set_latency(uint32_t latency, uint32_t margin_min); /* samples */
void audio_set_volume(uint32_t percent);
uint32_t audio_get_volume(void);
void audio_set_tone(uint32_t freq_hz); /* 0: off */
void audio_get(jb_snapshot_t *out, bool reset_extrema);
void audio_reset_stats(void);

/*
 * Record the next n samples sent to the DAC, for the debug shell. Blocks the
 * calling task for their duration. Returns false if it was too slow.
 */
bool audio_capture(int16_t *out, uint8_t *concealed, uint32_t n);

/* DMA position in the ring and cell kinds around it, for the debug shell */
uint32_t audio_read_position(void);
void audio_ring_map(char *out, uint32_t len, uint32_t samples_per_char);

#endif
