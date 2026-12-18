#include "board.h"

#include "app_config.h"

static void led_init(void)
{
    /* LD1 PB0 (green), LD2 PE1 (yellow), LD3 PB14 (red) */
    MODIFY_REG(GPIOB->MODER, (3u << (0 * 2)) | (3u << (14 * 2)),
               (1u << (0 * 2)) | (1u << (14 * 2)));
    MODIFY_REG(GPIOE->MODER, 3u << (1 * 2), 1u << (1 * 2));
}

/*
 * HSI 64 MHz / 8, or HSE 8 MHz from the ST-LINK (make CLOCK=hse) -> PLL1 x96 /2
 * -> CPU, /2 -> AXI/AHB, /2 -> APB. The APB1 timers run at half the CPU clock, an
 * exact multiple of 48 kHz:
 *
 *   CPU_MHZ  VCO  AXI, timers  APB  voltage      flash
 *   480      960  240          120  VOS0 boost   4 wait states
 *   384      768  192           96  VOS1         2 wait states
 *
 * VOS0 does not exist on the first silicon revisions (Y and older).
 */
#define PLL_N (CPU_MHZ / 4u) /* 8 MHz x N / 2 */
#if CPU_MHZ == 480
#define FLASH_WS FLASH_ACR_LATENCY_4WS
#else
#define FLASH_WS FLASH_ACR_LATENCY_2WS
#endif

static void voltage_init(void)
{
    /* Voltage scaling 1 (the LDO supply was selected by ExitRun0Mode) */
    MODIFY_REG(PWR->D3CR, PWR_D3CR_VOS, PWR_D3CR_VOS_0 | PWR_D3CR_VOS_1);
    while ((PWR->D3CR & PWR_D3CR_VOSRDY) == 0u) { }

#if CPU_MHZ == 480
    if ((DBGMCU->IDCODE >> DBGMCU_IDCODE_REV_ID_Pos) < 0x2000u) {
        /* Too old for 480 MHz: steady red LED, build with CPU_MHZ=384 */
        RCC->AHB4ENR |= RCC_AHB4ENR_GPIOBEN;
        (void)RCC->AHB4ENR;
        led_init();
        led_set(LED_RED, true);
        for (;;) { }
    }
    /* Overdrive on top of scale 1 gives scale 0 */
    RCC->APB4ENR |= RCC_APB4ENR_SYSCFGEN;
    (void)RCC->APB4ENR;
    SYSCFG->PWRCR |= SYSCFG_PWRCR_ODEN;
    (void)SYSCFG->PWRCR;
    while ((PWR->D3CR & PWR_D3CR_VOSRDY) == 0u) { }
#endif
}

static void clock_init(void)
{
    voltage_init();

#ifdef CLOCK_SOURCE_HSI
    /* Already running: it is the reset clock */
    RCC->PLLCKSELR = (8u << RCC_PLLCKSELR_DIVM1_Pos) | RCC_PLLCKSELR_PLLSRC_HSI;
#else
    RCC->CR |= RCC_CR_HSEBYP;
    RCC->CR |= RCC_CR_HSEON;
    while ((RCC->CR & RCC_CR_HSERDY) == 0u) { }
    RCC->PLLCKSELR = (1u << RCC_PLLCKSELR_DIVM1_Pos) | RCC_PLLCKSELR_PLLSRC_HSE;
#endif
    /* 8-16 MHz input range, wide VCO, P output only */
    RCC->PLLCFGR = RCC_PLLCFGR_PLL1RGE_3 | RCC_PLLCFGR_DIVP1EN;
    RCC->PLL1DIVR = ((PLL_N - 1u) << RCC_PLL1DIVR_N1_Pos) |
                    ((2u - 1u) << RCC_PLL1DIVR_P1_Pos) |
                    ((2u - 1u) << RCC_PLL1DIVR_Q1_Pos) |
                    ((2u - 1u) << RCC_PLL1DIVR_R1_Pos);
    RCC->CR |= RCC_CR_PLL1ON;
    while ((RCC->CR & RCC_CR_PLL1RDY) == 0u) { }

    FLASH->ACR = FLASH_WS | FLASH_ACR_WRHIGHFREQ_1;
    while ((FLASH->ACR & FLASH_ACR_LATENCY) != FLASH_WS) { }

    RCC->D1CFGR = RCC_D1CFGR_HPRE_DIV2 | RCC_D1CFGR_D1PPRE_DIV2;
    RCC->D2CFGR = RCC_D2CFGR_D2PPRE1_DIV2 | RCC_D2CFGR_D2PPRE2_DIV2;
    RCC->D3CFGR = RCC_D3CFGR_D3PPRE_DIV2;

    MODIFY_REG(RCC->CFGR, RCC_CFGR_SW, RCC_CFGR_SW_PLL1);
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_PLL1) { }
    SystemCoreClock = CPU_HZ;
}

static void mpu_init(void)
{
    ARM_MPU_Disable();

    /*
     * Region 0: no access to the external memory area, otherwise speculative
     * reads may hang the bus (sub-regions 0-2 and 7 keep the default map).
     */
    MPU->RNR  = 0;
    MPU->RBAR = 0x00000000u;
    MPU->RASR = ARM_MPU_RASR(1u, ARM_MPU_AP_NONE, 0u, 0u, 0u, 0u, 0x87u,
                             ARM_MPU_REGION_SIZE_4GB);

    /* Region 1: D2 SRAM, normal memory, not cacheable (TEX=1 C=0 B=0) */
    MPU->RNR  = 1;
    MPU->RBAR = D2_AHBSRAM_BASE;
    MPU->RASR = ARM_MPU_RASR(1u, ARM_MPU_AP_FULL, 1u, 1u, 0u, 0u, 0u,
                             ARM_MPU_REGION_SIZE_512KB);

    ARM_MPU_Enable(MPU_CTRL_PRIVDEFENA_Msk);
}

static void itcm_load(void)
{
    extern uint32_t _sitcm[], _eitcm[], _siitcm[];
    const uint32_t *src = _siitcm;
    for (uint32_t *dst = _sitcm; dst < _eitcm;) {
        *dst++ = *src++;
    }
    __DSB();
    __ISB();
}

static void dma_section_clear(void)
{
    extern uint32_t _sdma[], _edma[];
    for (uint32_t *p = _sdma; p < _edma;) {
        *p++ = 0;
    }
}

void board_init(void)
{
    itcm_load();
    clock_init();

    RCC->AHB2ENR |= RCC_AHB2ENR_D2SRAM1EN | RCC_AHB2ENR_D2SRAM2EN | RCC_AHB2ENR_D2SRAM3EN;
    RCC->AHB4ENR |= RCC_AHB4ENR_GPIOAEN | RCC_AHB4ENR_GPIOBEN | RCC_AHB4ENR_GPIOCEN |
                    RCC_AHB4ENR_GPIODEN | RCC_AHB4ENR_GPIOEEN | RCC_AHB4ENR_GPIOGEN;
    RCC->APB1LENR |= RCC_APB1LENR_TIM5EN;
    RCC->APB4ENR |= RCC_APB4ENR_SYSCFGEN;
    (void)RCC->APB4ENR;

    mpu_init();
    SCB_EnableICache();
    SCB_EnableDCache();
    dma_section_clear();

    NVIC_SetPriorityGrouping(3u); /* 4 bits of preemption priority */

    /* Cycle counter: profiling */
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR    = 0xC5ACCE55u;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    /* TIM5: microseconds */
    TIM5->PSC = TIM_APB1_HZ / 1000000u - 1u;
    TIM5->ARR = 0xFFFFFFFFu;
    TIM5->EGR = TIM_EGR_UG;
    TIM5->CR1 = TIM_CR1_CEN;

    led_init();
}

void led_set(led_t led, bool on)
{
    switch (led) {
    case LED_GREEN:  GPIOB->BSRR = on ? (1u << 0) : (1u << 16); break;
    case LED_YELLOW: GPIOE->BSRR = on ? (1u << 1) : (1u << 17); break;
    case LED_RED:    GPIOB->BSRR = on ? (1u << 14) : (1u << 30); break;
    }
}

void gpio_af(GPIO_TypeDef *port, uint32_t pin, uint32_t af)
{
    port->OSPEEDR |= 3u << (pin * 2u);
    port->PUPDR &= ~(3u << (pin * 2u));
    port->OTYPER &= ~(1u << pin);
    MODIFY_REG(port->AFR[pin >> 3], 0xFu << ((pin & 7u) * 4u), af << ((pin & 7u) * 4u));
    MODIFY_REG(port->MODER, 3u << (pin * 2u), 2u << (pin * 2u));
}

void delay_us(uint32_t us)
{
    uint32_t t0 = micros();
    while (micros() - t0 < us) { }
}
