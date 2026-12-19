/*
 * Opus decoding tasks, one for each channel (make OPUS=0 removes them).
 */
#ifndef OPUS_RX_H
#define OPUS_RX_H

#include <stdbool.h>
#include <stdint.h>

#include "opus_stream.h"

void opus_rx_init(void);

/* Reception, with the date of the packet already taken into account */
void opus_rx_push(uint32_t ch, const rtp_packet_t *pkt, uint32_t samples, bool in_order);
void opus_rx_restart(uint32_t ch);

void opus_rx_get(uint32_t ch, opus_stats_t *out);
void opus_rx_reset_stats(void);

#endif
