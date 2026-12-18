/*
 * Fatal error reporting on the debug UART, using polled output only.
 */
#include "fault.h"

#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"

#include "board.h"
#include "console.h"

static void __attribute__((noreturn)) halt(void)
{
    led_set(LED_RED, true);
    if (CoreDebug->DHCSR & CoreDebug_DHCSR_C_DEBUGEN_Msk) {
        __BKPT(0);
    }
    for (;;) { }
}

void panic(const char *what, const char *file, int line)
{
    char buf[160];
    __disable_irq();
    snprintf(buf, sizeof(buf), "\r\n*** PANIC: %s (%s:%d)\r\n", what, file, line);
    console_write_polled(buf);
    halt();
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    panic("stack overflow", name, 0);
}

void vApplicationMallocFailedHook(void)
{
    panic("FreeRTOS heap exhausted", "heap", 0);
}

/* Used by the fault handlers: frame = r0 r1 r2 r3 r12 lr pc xpsr */
void fault_report(const uint32_t *frame)
{
    char buf[200];
    snprintf(buf, sizeof(buf),
             "\r\n*** FAULT pc=%08lx lr=%08lx cfsr=%08lx hfsr=%08lx mmfar=%08lx bfar=%08lx\r\n",
             (unsigned long)frame[6], (unsigned long)frame[5], (unsigned long)SCB->CFSR,
             (unsigned long)SCB->HFSR, (unsigned long)SCB->MMFAR, (unsigned long)SCB->BFAR);
    console_write_polled(buf);
    halt();
}

__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile("tst   lr, #4        \n"
                   "ite   eq            \n"
                   "mrseq r0, msp       \n"
                   "mrsne r0, psp       \n"
                   "b     fault_report  \n");
}
