#include "net.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "lwip/autoip.h"
#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/igmp.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"

#include "app_config.h"
#include "audio_out.h"
#include "board.h"
#include "clock_cal.h"
#include "evlog.h"
#include "prof.h"
#include "ptp.h"
#include "rtp_session.h"

#define RX_BUFFERS     (ETH_RX_DESC + 8u)
#define NETMGR_PERIOD  pdMS_TO_TICKS(100)
#define IGMP_REPORT_PERIOD pdMS_TO_TICKS(60000)

/*
 * Zero-copy reception: each DMA buffer has its own custom pbuf. A buffer goes
 * back to the free list when lwIP frees the pbuf.
 */
typedef struct rx_buf {
    struct pbuf_custom pc; /* must be first */
    struct rx_buf *next;
    uint8_t *data;
} rx_buf_t;

static uint8_t   s_rx_data[RX_BUFFERS][ETH_BUF_SIZE] DMA_SECTION;
static rx_buf_t  s_rx_bufs[RX_BUFFERS];
static rx_buf_t *s_rx_free;

static struct netif  s_netif;
static TaskHandle_t  s_rx_task;
static volatile uint32_t s_irq_cycles;
static uint32_t      s_frame_start;
static eth_link_t    s_link;
static bool          s_dhcp = true;

uint32_t app_random(void)
{
    static uint32_t x;
    x ^= cycles() ^ ((const uint32_t *)UID_BASE)[0];
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

/* --- Reception --- */

static void rx_buf_free(struct pbuf *p)
{
    rx_buf_t *b = (rx_buf_t *)p;
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);
    bool was_empty = s_rx_free == NULL;
    b->next = s_rx_free;
    s_rx_free = b;
    SYS_ARCH_UNPROTECT(lev);
    if (was_empty) {
        xTaskNotifyGive(s_rx_task); /* descriptors may be waiting for it */
    }
}

static rx_buf_t *rx_buf_alloc(void)
{
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);
    rx_buf_t *b = s_rx_free;
    if (b != NULL) {
        s_rx_free = b->next;
    }
    SYS_ARCH_UNPROTECT(lev);
    return b;
}

static void rx_refill(void)
{
    rx_buf_t *b;
    while ((b = rx_buf_alloc()) != NULL) {
        if (!eth_rx_refill(b->data)) {
            SYS_ARCH_DECL_PROTECT(lev);
            SYS_ARCH_PROTECT(lev);
            b->next = s_rx_free;
            s_rx_free = b;
            SYS_ARCH_UNPROTECT(lev);
            return;
        }
    }
}

static void eth_rx_isr(void)
{
    BaseType_t woken = pdFALSE;
    s_irq_cycles = cycles();
    vTaskNotifyGiveFromISR(s_rx_task, &woken);
    portYIELD_FROM_ISR(woken);
}

uint32_t net_frame_start(void)
{
    return s_frame_start;
}

bool net_frame_timestamp(int64_t *ns)
{
    return eth_rx_timestamp(ns); /* lwIP runs before the next eth_rx_get() */
}

/*
 * Highest priority task. tcpip_input() takes the core lock and runs the stack
 * right here, down to the RTP callback.
 */
static void eth_rx_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t irq = s_irq_cycles; /* first: an interrupt may come in between */
        s_frame_start = cycles();
        prof_add(PROF_IRQ_TO_TASK, s_frame_start - irq);

        uint8_t *data;
        uint32_t len;
        while (eth_rx_get(&data, &len)) {
            uint32_t index = (uint32_t)(data - &s_rx_data[0][0]) / ETH_BUF_SIZE;
            rx_buf_t *b = &s_rx_bufs[index];
            rx_refill();

            struct pbuf *p = pbuf_alloced_custom(PBUF_RAW, (u16_t)len, PBUF_REF, &b->pc,
                                                 data, ETH_BUF_SIZE);
            if (len == 0u || p == NULL) {
                rx_buf_free(&b->pc.pbuf);
            } else if (s_netif.input(p, &s_netif) != ERR_OK) {
                pbuf_free(p);
            }
            s_frame_start = cycles();
        }
        rx_refill();
    }
}

/* --- Transmission and filtering, called by lwIP --- */

static err_t low_level_output(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    if (p->tot_len > ETH_BUF_SIZE) {
        return ERR_BUF;
    }
    uint8_t *buf = eth_tx_buffer();
    if (buf == NULL) {
        return ERR_MEM;
    }
    /* Copied: little traffic, and lwIP memory is in DTCM, out of DMA reach */
    pbuf_copy_partial(p, buf, p->tot_len, 0);
    eth_tx_send(p->tot_len);
    return ERR_OK;
}

static err_t igmp_filter(struct netif *netif, const ip4_addr_t *group,
                         enum netif_mac_filter_action action)
{
    (void)netif;
    const uint8_t mac[6] = { 0x01, 0x00, 0x5E, (uint8_t)(ip4_addr2(group) & 0x7Fu),
                             ip4_addr3(group), ip4_addr4(group) };
    if (action == NETIF_DEL_MAC_FILTER) {
        eth_mcast_remove(mac);
        return ERR_OK;
    }
    return eth_mcast_add(mac) ? ERR_OK : ERR_MEM;
}

static err_t netif_setup(struct netif *netif)
{
    netif->name[0]    = 'e';
    netif->name[1]    = 'n';
    netif->hostname   = APP_HOSTNAME;
    netif->mtu        = 1500;
    netif->flags      = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET |
                        NETIF_FLAG_IGMP;
    netif->output     = etharp_output;
    netif->linkoutput = low_level_output;
    netif_set_igmp_mac_filter(netif, igmp_filter);
    return ERR_OK;
}

static void on_netif_status(struct netif *netif)
{
    static uint32_t last;
    uint32_t ip = ip4_addr_get_u32(netif_ip4_addr(netif));
    if (ip != last) {
        last = ip;
        ev_log(EV_IP_ADDR, ip, 0);
    }
}

/* --- Supervision: link state, clock calibration, LEDs --- */

static bool net_up(void)
{
    /* Locally administered address derived from the chip unique ID */
    const uint32_t *uid = (const uint32_t *)UID_BASE;
    uint32_t h = uid[0] ^ (uid[1] * 2654435761u) ^ (uid[2] * 40503u);
    uint8_t mac[6] = { 0x02, 0x80, 0xE1, (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h };

    int err = eth_init(mac, eth_rx_isr);
    ev_log(EV_ETH_INIT, (uint32_t)-err, 0);

    LOCK_TCPIP_CORE();
    memcpy(s_netif.hwaddr, mac, sizeof(mac));
    s_netif.hwaddr_len = sizeof(mac);
    netif_add(&s_netif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4, NULL, netif_setup, tcpip_input);
    netif_set_default(&s_netif);
    netif_set_status_callback(&s_netif, on_netif_status);
    if (err == 0) {
        netif_set_up(&s_netif);
        if (s_dhcp) {
            dhcp_start(&s_netif);
        }
        rtp_session_start_default();
    }
    UNLOCK_TCPIP_CORE();

    if (err == 0) {
        rx_refill();
        eth_start();
    }
    return err == 0; /* otherwise the shell and the DAC still work */
}

static void link_update(void)
{
    eth_link_t now = { 0 };
    eth_phy_poll(&now);
    if (now.up == s_link.up && now.mbps == s_link.mbps && now.full_duplex == s_link.full_duplex) {
        return;
    }
    LOCK_TCPIP_CORE();
    if (s_link.up) {
        netif_set_link_down(&s_netif);
        ev_log(EV_LINK_DOWN, 0, 0);
    }
    if (now.up) {
        eth_set_link(&now);
        netif_set_link_up(&s_netif);
        ev_log(EV_LINK_UP, now.mbps, now.full_duplex);
    }
    s_link = now;
    UNLOCK_TCPIP_CORE();
    led_set(LED_YELLOW, now.up);
}

/*
 * A switch with IGMP snooping forgets a member after a few minutes without report. It is
 * up to a router to ask for them, and a small network has none.
 */
static void membership_update(void)
{
    static TickType_t last;
    if (xTaskGetTickCount() - last >= IGMP_REPORT_PERIOD) {
        last = xTaskGetTickCount();
        LOCK_TCPIP_CORE();
        igmp_report_groups(&s_netif);
        UNLOCK_TCPIP_CORE();
    }
}

static void clock_update(void)
{
    static bool logged;
    /* The correction itself is applied by the audio tick */
    if (clock_cal_poll() && !logged && clock_cal_windows() > 64u) {
        logged = true;
        ev_log(EV_CLOCK_CAL, (uint32_t)(int32_t)clock_cal_ppm(), 0);
    }
}

static void netmgr_task(void *arg)
{
    (void)arg;
    uint32_t concealed = 0;

    bool eth_ok = net_up();
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        clock_update();
        if (eth_ok) {
            link_update();
            membership_update();
#if PTP_ENABLED
            ptp_poll();
#endif
        }

        /* LEDs: any channel */
        bool     active = false;
        uint32_t total  = 0;
        for (uint32_t ch = 0; ch < AUDIO_CHANNELS; ch++) {
            jb_snapshot_t s;
            audio_get(ch, &s, false);
            active = active || s.active;
            total += s.stats.concealed;
        }
        led_set(LED_GREEN, active);
        led_set(LED_RED, total > concealed);
        concealed = total;

        vTaskDelayUntil(&wake, NETMGR_PERIOD);
    }
}

/* --- Public API --- */

struct netif *net_if(void)
{
    return &s_netif;
}

void net_get_link(eth_link_t *link)
{
    LOCK_TCPIP_CORE();
    *link = s_link;
    UNLOCK_TCPIP_CORE();
}

bool net_is_dhcp(void)
{
    return s_dhcp;
}

void net_use_dhcp(void)
{
    LOCK_TCPIP_CORE();
    s_dhcp = true;
    netif_set_addr(&s_netif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
    dhcp_start(&s_netif);
    UNLOCK_TCPIP_CORE();
}

void net_use_static(const ip4_addr_t *ip, const ip4_addr_t *mask, const ip4_addr_t *gw)
{
    LOCK_TCPIP_CORE();
    s_dhcp = false;
    dhcp_release_and_stop(&s_netif);
    autoip_stop(&s_netif);
    netif_set_addr(&s_netif, ip, mask, gw);
    UNLOCK_TCPIP_CORE();
}

void net_init(void)
{
    for (uint32_t i = 0; i < RX_BUFFERS; i++) {
        s_rx_bufs[i].pc.custom_free_function = rx_buf_free;
        s_rx_bufs[i].data = s_rx_data[i];
        s_rx_bufs[i].next = s_rx_free;
        s_rx_free = &s_rx_bufs[i];
    }
    tcpip_init(NULL, NULL);
    configASSERT(xTaskCreate(eth_rx_task, "eth_rx", 512, NULL, TASK_PRIO_ETH_RX, &s_rx_task));
    configASSERT(xTaskCreate(netmgr_task, "netmgr", 512, NULL, TASK_PRIO_NETMGR, NULL));
}
