/*
 * lwIP configuration: UDP/IGMP/DHCP, TCP for the web interface only, raw API,
 * core locking.
 *
 * The Ethernet task takes the core lock and runs the stack in its own context
 * (LWIP_TCPIP_CORE_LOCKING_INPUT), so an RTP packet goes from the DMA buffer to
 * the audio ring without any mailbox nor context switch.
 */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H

#include "app_config.h"

#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1
#define LWIP_TCPIP_CORE_LOCKING         1
#define LWIP_TCPIP_CORE_LOCKING_INPUT   1

void sys_lock_tcpip_core(void);
void sys_unlock_tcpip_core(void);
void sys_check_core_locking(void);
void sys_mark_tcpip_thread(void);
#define LOCK_TCPIP_CORE()               sys_lock_tcpip_core()
#define UNLOCK_TCPIP_CORE()             sys_unlock_tcpip_core()
#define LWIP_ASSERT_CORE_LOCKED()       sys_check_core_locking()
#define LWIP_MARK_TCPIP_THREAD()        sys_mark_tcpip_thread()
#define LWIP_FREERTOS_CHECK_CORE_LOCKING 1

#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_ARP                        1
#define LWIP_ICMP                       1
#define LWIP_UDP                        1
#define LWIP_TCP                        WEB_ENABLED
#define LWIP_IGMP                       1
#define LWIP_DHCP                       1
#define LWIP_AUTOIP                     1 /* 169.254.x.x when no DHCP server */
#define LWIP_DHCP_AUTOIP_COOP           1
#define LWIP_DHCP_AUTOIP_COOP_TRIES     3
#define LWIP_DNS                        0
#define LWIP_RAW                        0
#define LWIP_NETCONN                    0
#define LWIP_SOCKET                     0
#define IP_REASSEMBLY                   0
#define IP_FRAG                         0
#define LWIP_NETIF_HOSTNAME             1
#define LWIP_NETIF_LINK_CALLBACK        0
#define LWIP_NETIF_STATUS_CALLBACK      1

#define LWIP_SUPPORT_CUSTOM_PBUF        1 /* zero-copy reception */
#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        (12 * 1024)
#define PBUF_POOL_SIZE                  4
#define MEMP_NUM_PBUF                   32
#define MEMP_NUM_UDP_PCB                6 /* DHCP, 2 for RTP, 2 for PTP */
#define MEMP_NUM_IGMP_GROUP             5 /* all systems, 2 for RTP, PTP */

/*
 * TCP must not disturb RTP. Two segments in flight for each connection bound the
 * work done per lock, and out-of-order segments are dropped so that they never hold
 * the receive DMA buffers.
 */
#define TCP_MSS                         1460
#define TCP_WND                         (2 * TCP_MSS)
#define TCP_SND_BUF                     (2 * TCP_MSS)
#define TCP_SND_QUEUELEN                8
#define TCP_QUEUE_OOSEQ                 0
/*
 * The server closes first and keeps the port of the client for twice this time, 2 minutes
 * by default. lwIP refuses a new connection from that port until then: the client hangs.
 */
#define TCP_MSL                         1000UL
#define MEMP_NUM_TCP_PCB                10
#define MEMP_NUM_TCP_PCB_LISTEN         1
#define MEMP_NUM_TCP_SEG                32

/* Checksums are computed and verified by the MAC */
#define CHECKSUM_GEN_IP                 0
#define CHECKSUM_GEN_UDP                0
#define CHECKSUM_GEN_ICMP               0
#define CHECKSUM_GEN_TCP                0
#define CHECKSUM_CHECK_TCP              0
#define CHECKSUM_CHECK_IP               0
#define CHECKSUM_CHECK_UDP              0
#define CHECKSUM_CHECK_ICMP             0

#define TCPIP_THREAD_NAME               "tcpip"
#define TCPIP_THREAD_STACKSIZE          2048 /* bytes */
#define TCPIP_THREAD_PRIO               TASK_PRIO_TCPIP
#define TCPIP_MBOX_SIZE                 16

#define LWIP_STATS                      0

#endif
