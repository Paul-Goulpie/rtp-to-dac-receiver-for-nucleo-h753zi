/*
 * STM32H7 Ethernet MAC driver (RMII, LAN8742A PHY), register level.
 *
 * Reception is zero-copy: descriptors point to buffers owned by the caller.
 */
#ifndef ETH_DRV_H
#define ETH_DRV_H

#include <stdbool.h>
#include <stdint.h>

#define ETH_RX_DESC    16u
#define ETH_TX_DESC    8u
#define ETH_BUF_SIZE   1536u /* multiple of 32 */

typedef struct {
    uint32_t rx_frames;
    uint32_t rx_errors;  /* CRC, checksum, oversize */
    uint32_t rx_starved; /* DMA found no free descriptor */
    uint32_t tx_frames;
    uint32_t tx_dropped;
    uint32_t irqs;
} eth_stats_t;

typedef struct {
    bool     up;
    bool     full_duplex;
    uint32_t mbps;
} eth_link_t;

extern eth_stats_t g_eth_stats;

/* Returns 0, or a negative step number on failure. rx_isr runs in interrupt. */
int eth_init(const uint8_t mac[6], void (*rx_isr)(void));

/* Enable MAC and DMA. All RX descriptors should have been filled before. */
void eth_start(void);

/* Give a buffer to the DMA. Returns false if all descriptors are in use. */
bool eth_rx_refill(uint8_t *buf);

/*
 * Get the next received frame. Returns false if none. *len is 0 for a bad
 * frame: the buffer is returned anyway.
 */
bool eth_rx_get(uint8_t **buf, uint32_t *len);

/* TX: get a free buffer (NULL if none), fill it, then send it. */
uint8_t *eth_tx_buffer(void);
void eth_tx_send(uint32_t len);

/*
 * Dates from the MAC, in ns, while its timestamp counter runs (ptp_clock.h).
 * Reception: date of the frame returned last by eth_rx_get(), false if none.
 * Transmission: ask for the date of the next frame, then read it later.
 */
bool eth_rx_timestamp(int64_t *ns);
void eth_tx_timestamp_next(void);
bool eth_tx_timestamp_get(int64_t *ns);

/*
 * Multicast filter, 8 reference-counted addresses: exact for the first 3, by
 * 6-bit hash for the others (the stack drops what passes by accident).
 */
bool eth_mcast_add(const uint8_t mac[6]);
void eth_mcast_remove(const uint8_t mac[6]);

/* PHY access is slow (MDIO): call from a low priority task. */
void eth_phy_poll(eth_link_t *link);
void eth_set_link(const eth_link_t *link);

#endif
