/*
 * NUCLEO-H753ZI (MB1364) board support: clocks, memory attributes, LEDs.
 */
#ifndef BOARD_H
#define BOARD_H

#include <stdbool.h>
#include <stdint.h>

#include "stm32h7xx.h"

/* Non-cacheable D2 SRAM: everything shared with a DMA lives there. */
#define DMA_SECTION __attribute__((section(".dma_d2"), aligned(32)))
/* Zero wait state code, immune to cache misses. */
/*
 * Large CPU-only buffers, in the cached AXI SRAM. Not cleared at startup, and not
 * for a DMA.
 */
#define AXI_SECTION __attribute__((section(".axi"), aligned(32)))

#define ITCM_CODE   __attribute__((section(".itcm_text")))

typedef enum { LED_GREEN, LED_YELLOW, LED_RED } led_t;

void board_init(void);
void led_set(led_t led, bool on);
void gpio_af(GPIO_TypeDef *port, uint32_t pin, uint32_t af);

/* Free running 1 MHz counter (TIM5) */
static inline uint32_t micros(void)
{
    return TIM5->CNT;
}

static inline uint32_t cycles(void)
{
    return DWT->CYCCNT;
}

/* Busy wait, for initialization code only */
void delay_us(uint32_t us);

#endif
