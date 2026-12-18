/*
 * RTP reception endpoint: unicast or multicast UDP socket feeding the audio
 * ring.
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
    uint32_t   filtered;  /* sent to another address */
} rtp_session_t;

/* lwIP core lock must be held. */
void rtp_session_start_default(void);

/* These take the core lock. They return false if lwIP refused the setup. */
bool rtp_session_unicast(uint16_t port);
bool rtp_session_multicast(const ip4_addr_t *group, uint16_t port);
void rtp_session_stop(void);
void rtp_session_get(rtp_session_t *out);
void rtp_session_reset_counters(void);

#endif
