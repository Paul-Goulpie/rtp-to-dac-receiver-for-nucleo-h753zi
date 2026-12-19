/*
 * DAC outputs and sample clocks. Each channel plays its own stream, from its own
 * sender clock, so everything is duplicated:
 *
 *   TIMx update --TRGO--> DAC1 chN --request--> DMA1: ring    -> DAC
 *              \--request--------------------> DMA1: pattern -> TIMx ARR
 *
 *   channel 0: TIM6, PA4, DMA1 streams 0 and 1
 *   channel 1: TIM7, PA5, DMA1 streams 2 and 3
 *
 * The pattern stream rewrites the timer period at every sample, so the
 * sigma-delta runs at 48 kHz without any interrupt per sample. Its half and
 * full transfer interrupts are the 250 us control tick of the channel.
 *
 * Channels are numbered from 0 here, and from 1 in the shell and in the log.
 */
#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"
#include "jitter_buffer.h"

typedef enum { CODEC_L16, CODEC_OPUS } codec_t;

void audio_init(void);

/* What the stream contains. Returns false if it is not in this build. */
bool audio_set_codec(uint32_t ch, codec_t codec);
codec_t audio_get_codec(uint32_t ch);
const char *audio_codec_name(codec_t codec);
bool audio_codec_parse(const char *name, codec_t *codec);

/* Task context. Called for each RTP packet. */
void audio_rx(uint32_t ch, const rtp_packet_t *pkt);

/* For the decoding tasks: time before a sample is played, and decoded samples */
int32_t audio_time_left(uint32_t ch, uint32_t ts);
void audio_write(uint32_t ch, uint32_t ts, const int16_t *pcm, uint32_t n, bool synthetic,
                 bool in_order);

#define AUDIO_LATENCY_MAX_US 100000u
#define AUDIO_MARGIN_MAX_US  50000u
void audio_set_latency(uint32_t ch, uint32_t latency, uint32_t margin_min); /* samples */
/*
 * RTP timestamp of the stream when the PTP time is 0 ("mediaclk:direct=" in its SDP
 * description). Only used when the board is locked on a PTP master.
 */
void audio_set_media_offset(uint32_t ch, uint32_t offset);
uint32_t audio_get_media_offset(uint32_t ch);
void audio_set_volume(uint32_t ch, uint32_t percent);
uint32_t audio_get_volume(uint32_t ch);
void audio_set_tone(uint32_t ch, uint32_t freq_hz); /* 0: off */
void audio_get(uint32_t ch, jb_snapshot_t *out, bool reset_extrema);
void audio_reset_stats(void); /* all channels */

/*
 * Record the next n samples sent to the DAC, for the debug shell. Blocks the
 * calling task for their duration. Returns false if it was too slow.
 */
bool audio_capture(uint32_t ch, int16_t *out, uint8_t *concealed, uint32_t n);

/* DMA position in the ring and cell kinds around it, for the debug shell */
uint32_t audio_read_position(uint32_t ch);
void audio_ring_map(uint32_t ch, char *out, uint32_t len, uint32_t samples_per_char);

#endif
