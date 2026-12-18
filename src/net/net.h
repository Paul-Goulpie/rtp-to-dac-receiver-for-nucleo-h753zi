/*
 * Network interface: lwIP glue, link supervision, address configuration.
 */
#ifndef NET_H
#define NET_H

#include <stdbool.h>
#include <stdint.h>

#include "eth_drv.h"
#include "lwip/netif.h"

/* Starts lwIP and the network tasks. Call before the scheduler starts. */
void net_init(void);

struct netif *net_if(void);
void net_get_link(eth_link_t *link);

/* Address configuration. These take the lwIP core lock. */
void net_use_dhcp(void);
void net_use_static(const ip4_addr_t *ip, const ip4_addr_t *mask, const ip4_addr_t *gw);
bool net_is_dhcp(void);

/* Cycle counter when the current frame started to be processed. */
uint32_t net_frame_start(void);

/* Reception date of the current frame in PTP time, false if the MAC gave none. */
bool net_frame_timestamp(int64_t *ns);

#endif
