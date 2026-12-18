#include "console.h"

#include "app_config.h"
#include "board.h"
#include "stm32h7xx_ll_dmamux.h"

#define RX_SIZE 256u  /* power of two */
#define TX_SIZE 2048u /* power of two */

/* DMA2 stream 0: RX, stream 1: TX */
#define RX_DMA DMA2_Stream0
#define TX_DMA DMA2_Stream1

#define NOTIFY_RX 0
#define NOTIFY_TX 1

static char s_rx[RX_SIZE] DMA_SECTION;
static char s_tx[TX_SIZE] DMA_SECTION;

static TaskHandle_t s_reader;
static uint32_t s_rx_tail;

static volatile uint32_t s_tx_head;  /* written by the task */
static volatile uint32_t s_tx_tail;  /* advanced when a transfer completes */
static volatile uint32_t s_tx_inflight;
static TaskHandle_t volatile s_tx_waiter;

void console_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    RCC->APB1LENR |= RCC_APB1LENR_USART3EN;
    (void)RCC->APB1LENR;

    gpio_af(GPIOD, 8, 7);
    gpio_af(GPIOD, 9, 7);
    GPIOD->PUPDR |= 1u << (9 * 2); /* pull-up: quiet when the probe is absent */

    USART3->BRR = (PCLK1_HZ + CONSOLE_BAUD / 2u) / CONSOLE_BAUD;
    USART3->CR3 = USART_CR3_DMAR | USART_CR3_DMAT | USART_CR3_OVRDIS;
    USART3->CR1 = USART_CR1_TE | USART_CR1_RE | USART_CR1_IDLEIE | USART_CR1_UE;

    /* TRBUFF is mandatory for UART requests on DMA1/DMA2 (RM0433) */
    DMAMUX1_Channel8->CCR = LL_DMAMUX1_REQ_USART3_RX;
    RX_DMA->PAR  = (uint32_t)&USART3->RDR;
    RX_DMA->M0AR = (uint32_t)s_rx;
    RX_DMA->NDTR = RX_SIZE;
    RX_DMA->CR   = DMA_SxCR_TRBUFF | DMA_SxCR_MINC | DMA_SxCR_CIRC |
                   DMA_SxCR_HTIE | DMA_SxCR_TCIE;
    RX_DMA->CR  |= DMA_SxCR_EN;

    DMAMUX1_Channel9->CCR = LL_DMAMUX1_REQ_USART3_TX;
    TX_DMA->PAR = (uint32_t)&USART3->TDR;
    TX_DMA->CR  = DMA_SxCR_TRBUFF | DMA_SxCR_MINC | DMA_SxCR_DIR_0 | DMA_SxCR_TCIE;

    NVIC_SetPriority(USART3_IRQn, IRQ_PRIO_CONSOLE);
    NVIC_SetPriority(DMA2_Stream0_IRQn, IRQ_PRIO_CONSOLE);
    NVIC_SetPriority(DMA2_Stream1_IRQn, IRQ_PRIO_CONSOLE);
    NVIC_EnableIRQ(USART3_IRQn);
    NVIC_EnableIRQ(DMA2_Stream0_IRQn);
    NVIC_EnableIRQ(DMA2_Stream1_IRQn);
}

void console_set_reader(TaskHandle_t task)
{
    s_reader = task;
}

static void notify_reader_from_isr(void)
{
    BaseType_t woken = pdFALSE;
    if (s_reader != NULL) {
        vTaskNotifyGiveIndexedFromISR(s_reader, NOTIFY_RX, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

void USART3_IRQHandler(void)
{
    USART3->ICR = USART_ICR_IDLECF | USART_ICR_FECF | USART_ICR_NECF | USART_ICR_PECF;
    notify_reader_from_isr();
}

void DMA2_Stream0_IRQHandler(void)
{
    DMA2->LIFCR = DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTCIF0;
    notify_reader_from_isr();
}

size_t console_read(char *buf, size_t max)
{
    uint32_t head = (RX_SIZE - RX_DMA->NDTR) & (RX_SIZE - 1u);
    size_t n = 0;
    while (s_rx_tail != head && n < max) {
        buf[n++]  = s_rx[s_rx_tail];
        s_rx_tail = (s_rx_tail + 1u) & (RX_SIZE - 1u);
    }
    return n;
}

/* Start the next contiguous chunk. Critical section or DMA interrupt. */
static void tx_kick(void)
{
    uint32_t pending = s_tx_head - s_tx_tail;
    if (s_tx_inflight != 0u || pending == 0u) {
        return;
    }
    uint32_t at  = s_tx_tail & (TX_SIZE - 1u);
    uint32_t len = pending < TX_SIZE - at ? pending : TX_SIZE - at;

    s_tx_inflight = len;
    DMA2->LIFCR = DMA_LIFCR_CTCIF1 | DMA_LIFCR_CHTIF1 | DMA_LIFCR_CTEIF1 |
                  DMA_LIFCR_CDMEIF1 | DMA_LIFCR_CFEIF1;
    TX_DMA->M0AR = (uint32_t)&s_tx[at];
    TX_DMA->NDTR = len;
    __DSB();
    TX_DMA->CR |= DMA_SxCR_EN;
}

void DMA2_Stream1_IRQHandler(void)
{
    BaseType_t woken = pdFALSE;
    DMA2->LIFCR = DMA_LIFCR_CTCIF1;

    UBaseType_t key = taskENTER_CRITICAL_FROM_ISR();
    s_tx_tail += s_tx_inflight;
    s_tx_inflight = 0;
    tx_kick();
    TaskHandle_t waiter = s_tx_waiter;
    s_tx_waiter = NULL;
    taskEXIT_CRITICAL_FROM_ISR(key);

    if (waiter != NULL) {
        vTaskNotifyGiveIndexedFromISR(waiter, NOTIFY_TX, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

void console_write(const char *data, size_t len)
{
    while (len != 0u) {
        uint32_t room = TX_SIZE - (s_tx_head - s_tx_tail);
        if (room == 0u) {
            taskENTER_CRITICAL();
            bool full = s_tx_head - s_tx_tail == TX_SIZE;
            s_tx_waiter = full ? xTaskGetCurrentTaskHandle() : NULL;
            taskEXIT_CRITICAL();
            if (full) {
                ulTaskNotifyTakeIndexed(NOTIFY_TX, pdTRUE, portMAX_DELAY);
            }
            continue;
        }
        while (room != 0u && len != 0u) {
            s_tx[s_tx_head & (TX_SIZE - 1u)] = *data++;
            s_tx_head++;
            room--;
            len--;
        }
        __DMB();
        taskENTER_CRITICAL();
        tx_kick();
        taskEXIT_CRITICAL();
    }
}

void console_write_polled(const char *str)
{
    if ((RCC->APB1LENR & RCC_APB1LENR_USART3EN) == 0u) {
        return;
    }
    TX_DMA->CR &= ~DMA_SxCR_EN;
    USART3->CR3 &= ~USART_CR3_DMAT;
    while (*str != '\0') {
        while ((USART3->ISR & USART_ISR_TXE_TXFNF) == 0u) { }
        USART3->TDR = (uint8_t)*str++;
    }
    while ((USART3->ISR & USART_ISR_TC) == 0u) { }
}
