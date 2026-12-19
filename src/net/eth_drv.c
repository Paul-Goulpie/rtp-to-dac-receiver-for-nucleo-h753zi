#include "eth_drv.h"

#include <string.h>

#include "app_config.h"
#include "board.h"
#include "evlog.h"

/* --- DMA descriptors --- */

typedef struct {
    volatile uint32_t des0;
    volatile uint32_t des1;
    volatile uint32_t des2;
    volatile uint32_t des3;
} eth_desc_t;

#define DES3_OWN        (1u << 31)
#define DES3_CTXT       (1u << 30)
#define DES3_FD         (1u << 29)
#define DES3_LD         (1u << 28)
#define RDES3_RD_IOC    (1u << 30)
#define RDES3_RD_BUF1V  (1u << 24)
#define RDES3_WB_RS1V   (1u << 26)
#define RDES3_WB_ES     (1u << 15)
#define RDES3_WB_PL     0x7FFFu
#define RDES1_IPHE      (1u << 3)
#define RDES1_IPCE      (1u << 7)
#define RDES1_TSA       (1u << 14) /* a context descriptor follows, with the date */
#define TDES2_B1L       0x3FFFu
#define TDES2_TTSE      (1u << 30)
#define TDES3_WB_TTSS   (1u << 17)
#define TDES3_CIC_FULL  (3u << 16) /* IP header and payload checksum insertion */

static eth_desc_t s_rx_desc[ETH_RX_DESC] DMA_SECTION;
static eth_desc_t s_tx_desc[ETH_TX_DESC] DMA_SECTION;
static uint8_t    s_tx_buf[ETH_TX_DESC][ETH_BUF_SIZE] DMA_SECTION;

static uint8_t *s_rx_owner[ETH_RX_DESC]; /* buffer held by each descriptor */
static uint32_t s_rx_fill;               /* next descriptor to give */
static uint32_t s_rx_next;               /* next descriptor to read */
static uint32_t s_tx_next;
static bool     s_rx_dated;
static int64_t  s_rx_date;
static bool     s_tx_date_next;          /* date the next frame */
static int      s_tx_dated = -1;         /* descriptor that will hold the date */

static void (*s_rx_isr)(void);
eth_stats_t g_eth_stats;

/* --- PHY (LAN8742A) --- */

#define PHY_ADDR        0u
#define PHY_BCR         0u
#define PHY_BSR         1u
#define PHY_SCSR        31u
#define BCR_RESET       (1u << 15)
#define BCR_AUTONEG     (1u << 12)
#define BCR_AN_RESTART  (1u << 9)
#define BSR_LINK        (1u << 2)
#define BSR_AN_DONE     (1u << 5)
#define BCR_DEFAULT     (BCR_AUTONEG | BCR_AN_RESTART)

static bool mdio_wait(void)
{
    uint32_t t0 = micros();
    while (ETH->MACMDIOAR & ETH_MACMDIOAR_MB) {
        if (micros() - t0 > 1000u) {
            /* Read again: another task may have run in between, for more than the timeout */
            return (ETH->MACMDIOAR & ETH_MACMDIOAR_MB) == 0u;
        }
    }
    return true;
}

static void mdio_start(uint32_t reg, uint32_t op)
{
    /* MDC = HCLK / 102 = 2.4 MHz at most (limit: 2.5) */
    ETH->MACMDIOAR = (PHY_ADDR << ETH_MACMDIOAR_PA_Pos) | (reg << ETH_MACMDIOAR_RDA_Pos) |
                     ETH_MACMDIOAR_CR_DIV102 | op | ETH_MACMDIOAR_MB;
}

static uint16_t phy_read(uint32_t reg)
{
    mdio_start(reg, ETH_MACMDIOAR_MOC_RD);
    return mdio_wait() ? (uint16_t)ETH->MACMDIODR : 0xFFFFu;
}

static void phy_write(uint32_t reg, uint16_t value)
{
    ETH->MACMDIODR = value;
    mdio_start(reg, ETH_MACMDIOAR_MOC_WR);
    (void)mdio_wait();
}

void eth_phy_poll(eth_link_t *link)
{
    uint16_t bsr = phy_read(PHY_BSR); /* link bit is latched low */
    bsr = phy_read(PHY_BSR);

    link->up = bsr != 0xFFFFu && (bsr & BSR_LINK) != 0u && (bsr & BSR_AN_DONE) != 0u;
    if (link->up) {
        uint32_t speed = (phy_read(PHY_SCSR) >> 2) & 7u;
        link->mbps        = (speed & 2u) ? 100u : 10u;
        link->full_duplex = (speed & 4u) != 0u;
    }
}

void eth_set_link(const eth_link_t *link)
{
    MODIFY_REG(ETH->MACCR, ETH_MACCR_FES | ETH_MACCR_DM,
               (link->mbps == 100u ? ETH_MACCR_FES : 0u) |
               (link->full_duplex ? ETH_MACCR_DM : 0u));
}

/* --- Initialization --- */

static void pins_init(void)
{
    static const struct { GPIO_TypeDef *port; uint8_t pin; } pins[] = {
        { GPIOA, 1 },  /* REF_CLK */
        { GPIOA, 2 },  /* MDIO */
        { GPIOA, 7 },  /* CRS_DV */
        { GPIOB, 13 }, /* TXD1 */
        { GPIOC, 1 },  /* MDC */
        { GPIOC, 4 },  /* RXD0 */
        { GPIOC, 5 },  /* RXD1 */
        { GPIOG, 11 }, /* TX_EN */
        { GPIOG, 13 }, /* TXD0 */
    };
    for (uint32_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        gpio_af(pins[i].port, pins[i].pin, 11);
    }
}

int eth_init(const uint8_t mac[6], void (*rx_isr)(void))
{
    s_rx_isr = rx_isr;
    pins_init();

    /* RMII must be selected while the MAC is not clocked */
    MODIFY_REG(SYSCFG->PMCR, SYSCFG_PMCR_EPIS_SEL, SYSCFG_PMCR_EPIS_SEL_2);
    (void)SYSCFG->PMCR;
    RCC->AHB1ENR |= RCC_AHB1ENR_ETH1MACEN | RCC_AHB1ENR_ETH1TXEN | RCC_AHB1ENR_ETH1RXEN;
    (void)RCC->AHB1ENR;
    RCC->AHB1RSTR |= RCC_AHB1RSTR_ETH1MACRST;
    (void)RCC->AHB1RSTR;
    RCC->AHB1RSTR &= ~RCC_AHB1RSTR_ETH1MACRST;
    (void)RCC->AHB1RSTR;

    /* Completes only if the PHY provides the 50 MHz reference clock */
    ETH->DMAMR |= ETH_DMAMR_SWR;
    uint32_t t0 = micros();
    while (ETH->DMAMR & ETH_DMAMR_SWR) {
        if (micros() - t0 > 500000u) {
            return -1;
        }
    }

    ETH->MAC1USTCR = HCLK_HZ / 1000000u - 1u;

    phy_write(PHY_BCR, BCR_RESET);
    t0 = micros();
    while (phy_read(PHY_BCR) & BCR_RESET) {
        if (micros() - t0 > 500000u) {
            return -2;
        }
    }
    phy_write(PHY_BCR, BCR_DEFAULT);

    /* MAC: checksum offload, CRC stripped from received frames */
    ETH->MACCR  = ETH_MACCR_IPC | ETH_MACCR_CST | ETH_MACCR_ACS | ETH_MACCR_FES | ETH_MACCR_DM;
    ETH->MACPFR = 0; /* perfect filtering, broadcast accepted */
    ETH->MACA0HR = ((uint32_t)mac[5] << 8) | mac[4];
    ETH->MACA0LR = ((uint32_t)mac[3] << 24) | ((uint32_t)mac[2] << 16) |
                   ((uint32_t)mac[1] << 8) | mac[0];
    /* No statistics counter interrupt */
    ETH->MMCRIMR = 0xFFFFFFFFu;
    ETH->MMCTIMR = 0xFFFFFFFFu;

    /* Store and forward is required by the checksum engines */
    ETH->MTLTQOMR |= ETH_MTLTQOMR_TSF;
    ETH->MTLRQOMR |= ETH_MTLRQOMR_RSF;

    /* DMA */
    memset(s_rx_desc, 0, sizeof(s_rx_desc));
    memset(s_tx_desc, 0, sizeof(s_tx_desc));
    ETH->DMASBMR = ETH_DMASBMR_AAL | ETH_DMASBMR_FB;
    ETH->DMACCR  = 0; /* contiguous descriptors */
    ETH->DMACTCR = ETH_DMACTCR_TPBL_32PBL;
    ETH->DMACRCR = ETH_DMACRCR_RPBL_32PBL | (ETH_BUF_SIZE << ETH_DMACRCR_RBSZ_Pos);
    ETH->DMACTDRLR = ETH_TX_DESC - 1u;
    ETH->DMACTDLAR = (uint32_t)s_tx_desc;
    ETH->DMACTDTPR = (uint32_t)s_tx_desc;
    ETH->DMACRDRLR = ETH_RX_DESC - 1u;
    ETH->DMACRDLAR = (uint32_t)s_rx_desc;
    ETH->DMACIER = ETH_DMACIER_NIE | ETH_DMACIER_RIE | ETH_DMACIER_AIE | ETH_DMACIER_RBUE |
                   ETH_DMACIER_FBEE;

    NVIC_SetPriority(ETH_IRQn, IRQ_PRIO_ETH);
    return 0;
}

/*
 * The tail pointer is always one descriptor past the ring, which the DMA never
 * reaches: it runs until it finds a descriptor it does not own, and any write
 * to the tail pointer resumes it.
 */
static void rx_resume(void)
{
    __DSB();
    ETH->DMACRDTPR = (uint32_t)&s_rx_desc[ETH_RX_DESC];
}

void eth_start(void)
{
    ETH->DMACTCR |= ETH_DMACTCR_ST;
    ETH->DMACRCR |= ETH_DMACRCR_SR;
    ETH->MACCR |= ETH_MACCR_TE | ETH_MACCR_RE;
    rx_resume();
    NVIC_EnableIRQ(ETH_IRQn);
}

void ETH_IRQHandler(void)
{
    uint32_t sr = ETH->DMACSR;
    ETH->DMACSR = sr & (ETH_DMACSR_NIS | ETH_DMACSR_AIS | ETH_DMACSR_RI | ETH_DMACSR_TI |
                        ETH_DMACSR_RBU | ETH_DMACSR_FBE);
    (void)ETH->DMACSR;
    g_eth_stats.irqs++;

    if (sr & ETH_DMACSR_FBE) {
        ev_log(EV_ETH_DMA_ERR, sr, 0);
        NVIC_DisableIRQ(ETH_IRQn); /* fatal, the DMA is stopped */
    }
    if (sr & ETH_DMACSR_RBU) {
        g_eth_stats.rx_starved++;
    }
    s_rx_isr();
}

/* --- Reception (single task) --- */

bool eth_rx_refill(uint8_t *buf)
{
    uint32_t i = s_rx_fill;
    if (s_rx_owner[i] != NULL) {
        return false;
    }
    s_rx_owner[i]      = buf;
    s_rx_desc[i].des0  = (uint32_t)buf;
    s_rx_desc[i].des1  = 0;
    s_rx_desc[i].des2  = 0;
    __DMB();
    s_rx_desc[i].des3  = DES3_OWN | RDES3_RD_IOC | RDES3_RD_BUF1V;
    s_rx_fill = (i + 1u) % ETH_RX_DESC;
    rx_resume();
    return true;
}

static int64_t desc_date(const eth_desc_t *d)
{
    return (int64_t)d->des1 * 1000000000LL + (int64_t)d->des0;
}

/* The date is in the next descriptor, written just after the one of the frame */
static void rx_read_date(uint32_t i)
{
    const eth_desc_t *d = &s_rx_desc[i];
    if (s_rx_owner[i] == NULL) {
        return;
    }
    for (uint32_t n = 0; (d->des3 & DES3_OWN) != 0u; n++) {
        if (n == 200u) {
            return;
        }
    }
    __DMB();
    if (d->des3 & DES3_CTXT) {
        s_rx_date  = desc_date(d);
        s_rx_dated = true;
    }
}

bool eth_rx_timestamp(int64_t *ns)
{
    *ns = s_rx_date;
    return s_rx_dated;
}

bool eth_rx_get(uint8_t **buf, uint32_t *len)
{
    uint32_t i = s_rx_next;
    if (s_rx_owner[i] == NULL) {
        return false;
    }
    uint32_t des3 = s_rx_desc[i].des3;
    if (des3 & DES3_OWN) {
        return false;
    }
    __DMB();
    s_rx_dated = false;
    if (des3 & DES3_CTXT) { /* date already read with its frame: only a free buffer */
        *buf = s_rx_owner[i];
        *len = 0;
        s_rx_owner[i] = NULL;
        s_rx_next = (i + 1u) % ETH_RX_DESC;
        return true;
    }

    const uint32_t whole = DES3_FD | DES3_LD;
    bool ok = (des3 & (whole | DES3_CTXT | RDES3_WB_ES)) == whole;
    if (ok && (des3 & RDES3_WB_RS1V) && (s_rx_desc[i].des1 & (RDES1_IPHE | RDES1_IPCE))) {
        ok = false;
    }
    if (ok && (des3 & RDES3_WB_RS1V) && (s_rx_desc[i].des1 & RDES1_TSA)) {
        rx_read_date((i + 1u) % ETH_RX_DESC);
    }
    if (ok) {
        g_eth_stats.rx_frames++;
    } else {
        g_eth_stats.rx_errors++;
    }
    *buf = s_rx_owner[i];
    *len = ok ? (des3 & RDES3_WB_PL) : 0u;
    s_rx_owner[i] = NULL;
    s_rx_next = (i + 1u) % ETH_RX_DESC;
    return true;
}

/* --- Transmission (lwIP core lock held) --- */

uint8_t *eth_tx_buffer(void)
{
    if (s_tx_desc[s_tx_next].des3 & DES3_OWN) {
        g_eth_stats.tx_dropped++;
        return NULL;
    }
    return s_tx_buf[s_tx_next];
}

void eth_tx_send(uint32_t len)
{
    eth_desc_t *d = &s_tx_desc[s_tx_next];
    d->des0 = (uint32_t)s_tx_buf[s_tx_next];
    d->des1 = 0;
    d->des2 = len & TDES2_B1L;
    if (s_tx_date_next) {
        d->des2 |= TDES2_TTSE;
        s_tx_dated = (int)s_tx_next;
    } else if (s_tx_dated == (int)s_tx_next) {
        s_tx_dated = -1; /* never read, and lost now */
    }
    s_tx_date_next = false;
    __DMB();
    d->des3 = DES3_OWN | DES3_FD | DES3_LD | TDES3_CIC_FULL | len;
    s_tx_next = (s_tx_next + 1u) % ETH_TX_DESC;
    __DSB();
    ETH->DMACTDTPR = (uint32_t)&s_tx_desc[s_tx_next];
    g_eth_stats.tx_frames++;
}

void eth_tx_timestamp_next(void)
{
    s_tx_date_next = true;
    s_tx_dated     = -1;
}

bool eth_tx_timestamp_get(int64_t *ns)
{
    if (s_tx_dated < 0) {
        return false;
    }
    const eth_desc_t *d = &s_tx_desc[s_tx_dated];
    uint32_t des3 = d->des3;
    if (des3 & DES3_OWN) {
        return false;
    }
    __DMB();
    s_tx_dated = -1;
    *ns = desc_date(d);
    return (des3 & TDES3_WB_TTSS) != 0u;
}

/* --- Multicast filter --- */

#define MCAST_SLOTS 8u
#define MCAST_EXACT 3u /* address registers of the MAC */

static struct {
    uint8_t mac[6];
    uint8_t refs;
} s_mcast[MCAST_SLOTS];

/* The 6 upper bits of the CRC-32 of the address, as the MAC receives it */
static uint32_t mcast_hash(const uint8_t mac[6])
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 6u; i++) {
        crc ^= mac[i];
        for (uint32_t b = 0; b < 8u; b++) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    return __RBIT(~crc) >> 26;
}

static void mcast_apply_hash(void)
{
    uint32_t table[2] = { 0, 0 };
    for (uint32_t i = MCAST_EXACT; i < MCAST_SLOTS; i++) {
        if (s_mcast[i].refs != 0u) {
            uint32_t h = mcast_hash(s_mcast[i].mac);
            table[h >> 5] |= 1u << (h & 31u);
        }
    }
    ETH->MACHT0R = table[0];
    ETH->MACHT1R = table[1];
    ETH->MACPFR  = (table[0] | table[1]) ? ETH_MACPFR_HPF | ETH_MACPFR_HMC : 0u;
}

static void mcast_apply(uint32_t slot)
{
    if (slot >= MCAST_EXACT) {
        mcast_apply_hash();
        return;
    }
    const uint8_t *m = s_mcast[slot].mac;
    volatile uint32_t *hr = &ETH->MACA1HR + 2u * slot;
    volatile uint32_t *lr = &ETH->MACA1LR + 2u * slot;
    if (s_mcast[slot].refs == 0u) {
        *hr = 0;
        *lr = 0;
        return;
    }
    *hr = ETH_MACAHR_AE | ((uint32_t)m[5] << 8) | m[4];
    *lr = ((uint32_t)m[3] << 24) | ((uint32_t)m[2] << 16) | ((uint32_t)m[1] << 8) | m[0];
}

bool eth_mcast_add(const uint8_t mac[6])
{
    int free_slot = -1;
    for (uint32_t i = 0; i < MCAST_SLOTS; i++) {
        if (s_mcast[i].refs == 0u) {
            free_slot = free_slot < 0 ? (int)i : free_slot;
        } else if (memcmp(s_mcast[i].mac, mac, 6) == 0) {
            s_mcast[i].refs++;
            return true;
        }
    }
    if (free_slot < 0) {
        return false;
    }
    memcpy(s_mcast[free_slot].mac, mac, 6);
    s_mcast[free_slot].refs = 1;
    mcast_apply((uint32_t)free_slot);
    return true;
}

void eth_mcast_remove(const uint8_t mac[6])
{
    for (uint32_t i = 0; i < MCAST_SLOTS; i++) {
        if (s_mcast[i].refs != 0u && memcmp(s_mcast[i].mac, mac, 6) == 0) {
            if (--s_mcast[i].refs == 0u) {
                mcast_apply(i);
            }
            return;
        }
    }
}
