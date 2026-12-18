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

static rtp_session_t   s_cfg;
static struct udp_pcb *s_pcb;

/* Runs in the eth_rx task, directly on the DMA buffer. */
static void on_datagram(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                        const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    (void)pcb;
    uint32_t t0 = cycles();
    prof_add(PROF_STACK, t0 - net_frame_start());

    const ip4_addr_t *dest = ip4_current_dest_addr();
    bool wanted = s_cfg.mode == RTP_MULTICAST ? ip4_addr_eq(dest, &s_cfg.group)
                                              : !ip4_addr_ismulticast(dest);
    s_cfg.datagrams++;
    if (!wanted) {
        s_cfg.filtered++;
    } else {
        rtp_packet_t pkt;
        /* A received frame always fits in one DMA buffer: p is contiguous */
        if (p->len == p->tot_len && rtp_parse(p->payload, p->len, &pkt)) {
            ip4_addr_copy(s_cfg.src_ip, *ip_2_ip4(addr));
            s_cfg.src_port = port;
            audio_rx(&pkt);
        } else {
            s_cfg.invalid++;
        }
    }
    pbuf_free(p);
    prof_add(PROF_JITTER_BUF, cycles() - t0);
}

static void stop_locked(void)
{
    if (s_pcb != NULL) {
        udp_remove(s_pcb);
        s_pcb = NULL;
    }
    if (s_cfg.mode == RTP_MULTICAST) {
        igmp_leavegroup_netif(net_if(), &s_cfg.group);
    }
    s_cfg = (rtp_session_t){ .mode = RTP_OFF };
}

static bool start_locked(rtp_mode_t mode, const ip4_addr_t *group, uint16_t port)
{
    stop_locked();

    s_pcb = udp_new();
    if (s_pcb == NULL || udp_bind(s_pcb, IP4_ADDR_ANY, port) != ERR_OK) {
        stop_locked();
        return false;
    }
    if (mode == RTP_MULTICAST) {
        err_t err = igmp_joingroup_netif(net_if(), group);
        if (err != ERR_OK) {
            ev_log(EV_IGMP_ERROR, ip4_addr_get_u32(group), (uint32_t)(int32_t)err);
            stop_locked();
            return false;
        }
        ip4_addr_copy(s_cfg.group, *group);
    }
    s_cfg.mode = mode;
    s_cfg.port = port;
    udp_recv(s_pcb, on_datagram, NULL);
    ev_log(EV_RTP_LISTEN, ip4_addr_get_u32(&s_cfg.group), port);
    return true;
}

void rtp_session_start_default(void)
{
#ifdef RTP_DEFAULT_GROUP
    ip4_addr_t group;
    if (ip4addr_aton(RTP_DEFAULT_GROUP, &group) && ip4_addr_ismulticast(&group)) {
        (void)start_locked(RTP_MULTICAST, &group, RTP_DEFAULT_PORT);
        return;
    }
#endif
    (void)start_locked(RTP_UNICAST, NULL, RTP_DEFAULT_PORT);
}

bool rtp_session_unicast(uint16_t port)
{
    LOCK_TCPIP_CORE();
    bool ok = start_locked(RTP_UNICAST, NULL, port);
    UNLOCK_TCPIP_CORE();
    return ok;
}

bool rtp_session_multicast(const ip4_addr_t *group, uint16_t port)
{
    LOCK_TCPIP_CORE();
    bool ok = start_locked(RTP_MULTICAST, group, port);
    UNLOCK_TCPIP_CORE();
    return ok;
}

void rtp_session_stop(void)
{
    LOCK_TCPIP_CORE();
    stop_locked();
    ev_log(EV_RTP_STOPPED, 0, 0);
    UNLOCK_TCPIP_CORE();
}

void rtp_session_get(rtp_session_t *out)
{
    LOCK_TCPIP_CORE();
    *out = s_cfg;
    UNLOCK_TCPIP_CORE();
}

void rtp_session_reset_counters(void)
{
    LOCK_TCPIP_CORE();
    s_cfg.datagrams = 0;
    s_cfg.invalid   = 0;
    s_cfg.filtered  = 0;
    UNLOCK_TCPIP_CORE();
}
