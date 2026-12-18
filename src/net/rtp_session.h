/*
 * RTP reception endpoints, one for each audio channel: unicast or multicast, on
 * any port. Channels may share a port, and even play the same stream.
 */
#ifndef RTP_SESSION_H
#define RTP_SESSION_H

#include <stdbool.h>
#include <stdint.h>

#include "lwip/ip_addr.h"

typedef enum { RTP_OFF, RTP_UNICAST, RTP_MULTICAST } rtp_mode_t;

typedef struct {
    rtp_mode_t mode;
    ip4_addr_t group;
    uint16_t   port;
    ip4_addr_t src_ip;    /* last sender */
    uint16_t   src_port;
    uint32_t   datagrams;
    uint32_t   invalid;   /* not RTP */
    uint32_t   filtered;  /* right port, but sent to an address no channel wants */
} rtp_session_t;

/* lwIP core lock must be held. */
void rtp_session_start_default(void);

/* These take the core lock. They return false if lwIP refused the setup. */
bool rtp_session_unicast(uint32_t ch, uint16_t port);
bool rtp_session_multicast(uint32_t ch, const ip4_addr_t *group, uint16_t port);
void rtp_session_stop(uint32_t ch);
void rtp_session_get(uint32_t ch, rtp_session_t *out);
void rtp_session_reset_counters(void); /* all channels */

#endif
