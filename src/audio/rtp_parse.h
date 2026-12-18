/*
 * Minimal RTP (RFC 3550) header parser. Portable, no dependency.
 */
#ifndef RTP_PARSE_H
#define RTP_PARSE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const uint8_t *payload;
    uint32_t       payload_len; /* bytes, padding removed */
    uint32_t       timestamp;
    uint32_t       ssrc;
    uint16_t       seq;
    uint8_t        payload_type;
    bool           marker;
} rtp_packet_t;

/* Returns false if the datagram is not a well formed RTP packet. */
bool rtp_parse(const uint8_t *data, uint32_t len, rtp_packet_t *out);

#endif
