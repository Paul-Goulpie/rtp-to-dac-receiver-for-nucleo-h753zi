#include "rtp_parse.h"

#define RTP_HEADER_LEN 12u

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}

bool rtp_parse(const uint8_t *data, uint32_t len, rtp_packet_t *out)
{
    if (len < RTP_HEADER_LEN || (data[0] >> 6) != 2u) {
        return false;
    }

    uint32_t offset = RTP_HEADER_LEN + 4u * (data[0] & 0x0Fu); /* CSRC list */

    if (data[0] & 0x10u) { /* header extension */
        if (len < offset + 4u) {
            return false;
        }
        offset += 4u + 4u * be16(&data[offset + 2u]);
    }
    if (len < offset) {
        return false;
    }
    if (data[0] & 0x20u) { /* padding: last byte holds its length */
        uint32_t pad = data[len - 1u];
        if (pad == 0u || pad > len - offset) {
            return false;
        }
        len -= pad;
    }

    out->payload      = data + offset;
    out->payload_len  = len - offset;
    out->marker       = (data[1] & 0x80u) != 0u;
    out->payload_type = data[1] & 0x7Fu;
    out->seq          = be16(&data[2]);
    out->timestamp    = be32(&data[4]);
    out->ssrc         = be32(&data[8]);
    return true;
}
