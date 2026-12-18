#include "ptp.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "lwip/igmp.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

#include "app_config.h"
#include "evlog.h"
#include "net.h"
#include "ptp_clock.h"

#define DSCP_EF 0xB8u /* expedited forwarding, as asked by AES67 */

#if AUDIO_FS_HZ != 48000
#error "ptp_media_clock() is written for 48 kHz"
#endif

/* All protected by the lwIP core lock, except the two volatile flags */
static ptp_core_t      s_core;
static struct udp_pcb *s_event, *s_general;
static uint32_t        s_master_ip;
static uint8_t         s_domain;
static bool            s_wanted = PTP_START; /* before the network is up */
static volatile bool   s_enabled;
static volatile bool   s_locked;

static uint32_t now_ms(void)
{
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static void group_address(ip4_addr_t *group)
{
    IP4_ADDR(group, 224, 0, 1, 129);
}

/* Publish the state after each call to the core */
static void update(void)
{
    static bool    locked, had_master;
    static uint8_t port[10] __attribute__((aligned(4)));
    s_locked = s_core.locked;
    if (s_core.locked != locked) {
        locked = s_core.locked;
        ev_log(locked ? EV_PTP_LOCKED : EV_PTP_UNLOCKED,
               (uint32_t)(int32_t)(s_core.integ / 1000.0f), (uint32_t)s_core.delay);
    }
    const ptp_master_t *m = ptp_core_master(&s_core);
    if (m == NULL) {
        if (had_master && s_enabled) {
            ev_log(EV_PTP_NO_MASTER, 0, 0);
        }
        had_master = false;
    } else if (!had_master || memcmp(port, m->port, sizeof(port)) != 0) {
        had_master = true;
        memcpy(port, m->port, sizeof(port));
        ev_log(EV_PTP_MASTER, lwip_htonl(*(const uint32_t *)(const void *)port),
               lwip_htonl(*(const uint32_t *)(const void *)(port + 4)));
    }
}

/* Runs in the eth_rx task */
static void on_message(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr,
                       u16_t port)
{
    (void)arg; (void)port;
    int64_t ts;
    bool    dated = pcb == s_event && net_frame_timestamp(&ts);
    if (p->len == p->tot_len) {
        ptp_core_rx(&s_core, p->payload, p->len, dated ? &ts : NULL, now_ms());
        const ptp_master_t *m = ptp_core_master(&s_core);
        if (m != NULL && p->len >= 30u &&
            memcmp(m->port, (const uint8_t *)p->payload + 20, sizeof(m->port)) == 0) {
            s_master_ip = ip4_addr_get_u32(ip_2_ip4(addr));
        }
        update();
    }
    pbuf_free(p);
}

static struct udp_pcb *open_port(uint16_t port)
{
    struct udp_pcb *pcb = udp_new();
    if (pcb == NULL) {
        return NULL;
    }
    if (udp_bind(pcb, IP4_ADDR_ANY, port) != ERR_OK) {
        udp_remove(pcb);
        return NULL;
    }
    udp_set_multicast_ttl(pcb, 1);
    pcb->tos = DSCP_EF;
    udp_recv(pcb, on_message, NULL);
    return pcb;
}

static void core_init(void)
{
    const uint8_t *mac = net_if()->hwaddr;
    const uint8_t identity[8] = { mac[0], mac[1], mac[2], 0xFF, 0xFE, mac[3], mac[4], mac[5] };
    ptp_core_init(&s_core, &ptp_clock_ops, identity, s_domain);
    s_master_ip = 0;
    update();
}

static void stop_locked(void)
{
    ip4_addr_t group;
    group_address(&group);
    if (s_enabled) {
        igmp_leavegroup_netif(net_if(), &group);
    }
    if (s_event != NULL) {
        udp_remove(s_event);
        s_event = NULL;
    }
    if (s_general != NULL) {
        udp_remove(s_general);
        s_general = NULL;
    }
    bool was = s_enabled;
    s_enabled     = false;
    s_core.state  = PTP_OFF;
    s_core.locked = false;
    s_core.best   = -1;
    update(); /* the audio leaves the PTP time before it stops */
    if (was) {
        ptp_clock_stop();
        ev_log(EV_PTP_OFF, 0, 0);
    }
}

static bool start_locked(void)
{
    ip4_addr_t group;
    group_address(&group);
    if (s_enabled) {
        return true;
    }
    s_event   = open_port(PTP_EVENT_PORT);
    s_general = open_port(PTP_GENERAL_PORT);
    if (s_event == NULL || s_general == NULL || igmp_joingroup_netif(net_if(), &group) != ERR_OK) {
        stop_locked();
        return false;
    }
    ptp_clock_start();
    s_enabled = true;
    core_init();
    ev_log(EV_PTP_ON, s_domain, 0);
    return true;
}

bool ptp_enable(bool on)
{
    bool ok = true;
    LOCK_TCPIP_CORE();
    s_wanted = false; /* the request replaces the startup setting */
    if (on) {
        ok = start_locked();
    } else {
        stop_locked();
    }
    UNLOCK_TCPIP_CORE();
    return ok;
}

void ptp_set_domain(uint8_t domain)
{
    LOCK_TCPIP_CORE();
    if (domain != s_domain) {
        s_domain = domain;
        if (s_enabled) {
            core_init();
        }
    }
    UNLOCK_TCPIP_CORE();
}

/* Returns true if a Delay_Req has been sent */
static bool send_delay_req(void)
{
    uint8_t    msg[PTP_DELAY_REQ_LEN];
    ip_addr_t  group;
    if (!ptp_core_delay_req(&s_core, msg, now_ms())) {
        return false;
    }
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, sizeof(msg), PBUF_RAM);
    if (p == NULL) {
        return false;
    }
    group_address(ip_2_ip4(&group));
    memcpy(p->payload, msg, sizeof(msg));
    eth_tx_timestamp_next();
    err_t err = udp_sendto_if(s_event, p, &group, PTP_EVENT_PORT, net_if());
    pbuf_free(p);
    return err == ERR_OK;
}

void ptp_poll(void)
{
    bool sent = false;
    LOCK_TCPIP_CORE();
    if (s_wanted) {
        s_wanted = false;
        (void)start_locked();
    }
    if (s_enabled) {
        ptp_core_poll(&s_core, now_ms());
        update();
        sent = send_delay_req();
    }
    UNLOCK_TCPIP_CORE();

    /* On the wire within microseconds, unless other frames are waiting */
    for (uint32_t i = 0; sent && i < 5u; i++) {
        int64_t t3;
        vTaskDelay(1);
        LOCK_TCPIP_CORE();
        if (!s_enabled) {
            sent = false;
        } else if (eth_tx_timestamp_get(&t3)) {
            ptp_core_delay_sent(&s_core, t3);
            sent = false;
        }
        UNLOCK_TCPIP_CORE();
    }
}

void ptp_get(ptp_status_t *out)
{
    uint32_t ns;
    memset(out, 0, sizeof(*out));
    LOCK_TCPIP_CORE();
    const ptp_master_t *m = s_enabled ? ptp_core_master(&s_core) : NULL;
    out->enabled = s_enabled;
    out->domain  = s_domain;
    out->state   = s_core.state;
    out->locked  = s_core.locked;
    if (m != NULL) {
        out->has_master = true;
        out->master_ip  = s_master_ip;
        memcpy(out->master, m->port, sizeof(out->master));
        memcpy(out->grandmaster, m->data.identity, sizeof(out->grandmaster));
    }
    if (s_enabled) {
        ptp_clock_read(&out->seconds, &ns);
    }
    out->offset_ns = (float)s_core.offset;
    out->noise_ns  = s_core.noise;
    out->delay_ns  = (float)s_core.delay;
    out->ppb       = s_core.integ;
    out->stats     = s_core.stats;
    UNLOCK_TCPIP_CORE();
}

void ptp_reset_stats(void)
{
    LOCK_TCPIP_CORE();
    memset(&s_core.stats, 0, sizeof(s_core.stats));
    UNLOCK_TCPIP_CORE();
}

bool ptp_media_clock(uint32_t *samples, float *frac)
{
    uint32_t sec, ns;
    if (!s_locked) {
        return false;
    }
    ptp_clock_read(&sec, &ns);
    uint32_t scaled = ns * 3u; /* 48000 / 1e9 = 3 / 62500, and 3e9 fits in 32 bits */
    *samples = sec * AUDIO_FS_HZ + scaled / 62500u;
    *frac    = (float)(scaled % 62500u) * (1.0f / 62500.0f);
    return true;
}

const char *ptp_state_name(const ptp_status_t *s)
{
    static const char *const names[] = { "off", "no master", "acquiring", "acquiring" };
    return s->locked ? "locked" : names[s->state];
}
