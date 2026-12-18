#include "rtp_session.h"

#include "lwip/igmp.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

#include "app_config.h"
#include "audio_out.h"
#include "board.h"
#include "evlog.h"
#include "net.h"
#include "prof.h"

static rtp_session_t s_cfg[AUDIO_CHANNELS];

/*
 * One socket for each port in use: lwIP refuses to bind two of them to the same
 * port, which is common with multicast (5004 everywhere, one group per stream).
 */
static struct udp_pcb *s_pcb[AUDIO_CHANNELS];

static bool wants(const rtp_session_t *s, uint16_t port, const ip4_addr_t *dest)
{
    if (s->mode == RTP_OFF || s->port != port) {
        return false;
    }
    return s->mode == RTP_MULTICAST ? ip4_addr_eq(dest, &s->group) : !ip4_addr_ismulticast(dest);
}

/* Runs in the eth_rx task, directly on the DMA buffer. */
static void on_datagram(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                        const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    uint32_t t0 = cycles();
    prof_add(PROF_STACK, t0 - net_frame_start());

    const ip4_addr_t *dest = ip4_current_dest_addr();
    rtp_packet_t pkt;
    /* A received frame always fits in one DMA buffer: p is contiguous */
    bool valid  = p->len == p->tot_len && rtp_parse(p->payload, p->len, &pkt);
    bool wanted = false;

    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        rtp_session_t *s = &s_cfg[ch];
        if (!wants(s, pcb->local_port, dest)) {
            continue;
        }
        wanted = true;
        s->datagrams++;
        if (valid) {
            ip4_addr_copy(s->src_ip, *ip_2_ip4(addr));
            s->src_port = port;
            audio_rx(ch, &pkt);
        } else {
            s->invalid++;
        }
    }
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS && !wanted; ch++) {
        if (s_cfg[ch].mode != RTP_OFF && s_cfg[ch].port == pcb->local_port) {
            s_cfg[ch].filtered++;
        }
    }
    pbuf_free(p);
    prof_add(PROF_JITTER_BUF, cycles() - t0);
}

static bool port_in_use(uint16_t port)
{
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        if (s_cfg[ch].mode != RTP_OFF && s_cfg[ch].port == port) {
            return true;
        }
    }
    return false;
}

/* Close the socket of 'port' unless a channel still needs it */
static void release_port(uint16_t port)
{
    for (uint32_t i = 0; i < AUDIO_CHANNELS; i++) {
        if (s_pcb[i] != NULL && s_pcb[i]->local_port == port && !port_in_use(port)) {
            udp_remove(s_pcb[i]);
            s_pcb[i] = NULL;
        }
    }
}

static bool open_port(uint16_t port)
{
    struct udp_pcb **slot = NULL;
    for (uint32_t i = 0; i < AUDIO_CHANNELS; i++) {
        if (s_pcb[i] == NULL) {
            slot = &s_pcb[i];
        } else if (s_pcb[i]->local_port == port) {
            return true;
        }
    }
    struct udp_pcb *pcb = slot != NULL ? udp_new() : NULL;
    if (pcb == NULL) {
        return false;
    }
    if (udp_bind(pcb, IP4_ADDR_ANY, port) != ERR_OK) {
        udp_remove(pcb);
        return false;
    }
    udp_recv(pcb, on_datagram, NULL);
    *slot = pcb;
    return true;
}

static void stop_locked(uint32_t ch)
{
    rtp_session_t was = s_cfg[ch];
    s_cfg[ch] = (rtp_session_t){ .mode = RTP_OFF };
    if (was.mode == RTP_MULTICAST) {
        igmp_leavegroup_netif(net_if(), &was.group); /* lwIP counts the users */
    }
    if (was.mode != RTP_OFF) {
        release_port(was.port);
    }
}

static bool start_locked(uint32_t ch, rtp_mode_t mode, const ip4_addr_t *group, uint16_t port)
{
    stop_locked(ch);

    if (!open_port(port)) {
        return false;
    }
    if (mode == RTP_MULTICAST) {
        err_t err = igmp_joingroup_netif(net_if(), group);
        if (err != ERR_OK) {
            ev_log_channel(EV_IGMP_ERROR, ch + 1u, ip4_addr_get_u32(group), (uint32_t)(int32_t)err);
            release_port(port);
            return false;
        }
        ip4_addr_copy(s_cfg[ch].group, *group);
    }
    s_cfg[ch].mode = mode;
    s_cfg[ch].port = port;
    ev_log_channel(EV_RTP_LISTEN, ch + 1u, ip4_addr_get_u32(&s_cfg[ch].group), port);
    return true;
}

#ifndef RTP_DEFAULT_GROUP
#define RTP_DEFAULT_GROUP ""
#endif
#ifndef RTP_DEFAULT_GROUP2
#define RTP_DEFAULT_GROUP2 ""
#endif

void rtp_session_start_default(void)
{
    static const char *const groups[AUDIO_CHANNELS] = { RTP_DEFAULT_GROUP, RTP_DEFAULT_GROUP2 };
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        ip4_addr_t group;
        bool multicast = groups[ch][0] != '\0' && ip4addr_aton(groups[ch], &group) &&
                         ip4_addr_ismulticast(&group);
        (void)start_locked(ch, multicast ? RTP_MULTICAST : RTP_UNICAST, multicast ? &group : NULL,
                           RTP_DEFAULT_PORT(ch));
    }
}

bool rtp_session_unicast(uint32_t ch, uint16_t port)
{
    LOCK_TCPIP_CORE();
    bool ok = start_locked(ch, RTP_UNICAST, NULL, port);
    UNLOCK_TCPIP_CORE();
    return ok;
}

bool rtp_session_multicast(uint32_t ch, const ip4_addr_t *group, uint16_t port)
{
    LOCK_TCPIP_CORE();
    bool ok = start_locked(ch, RTP_MULTICAST, group, port);
    UNLOCK_TCPIP_CORE();
    return ok;
}

void rtp_session_stop(uint32_t ch)
{
    LOCK_TCPIP_CORE();
    stop_locked(ch);
    ev_log_channel(EV_RTP_STOPPED, ch + 1u, 0, 0);
    UNLOCK_TCPIP_CORE();
}

void rtp_session_get(uint32_t ch, rtp_session_t *out)
{
    LOCK_TCPIP_CORE();
    *out = s_cfg[ch];
    UNLOCK_TCPIP_CORE();
}

void rtp_session_reset_counters(void)
{
    LOCK_TCPIP_CORE();
    for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
        s_cfg[ch].datagrams = 0;
        s_cfg[ch].invalid   = 0;
        s_cfg[ch].filtered  = 0;
    }
    UNLOCK_TCPIP_CORE();
}
