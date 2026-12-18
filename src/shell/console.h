/*
 * Debug UART: USART3 (PD8/PD9), routed to the ST-LINK virtual COM port.
 * Reception and transmission both use DMA2.
 */
#ifndef CONSOLE_H
#define CONSOLE_H

#include <stddef.h>
#include <stdint.h>

#include "FreeRTOS.h"
#include "task.h"

void console_init(void);

/* Task that reads the console: notified (index 0) when bytes arrive. */
void console_set_reader(TaskHandle_t task);

/* Copy pending received bytes, returns their number. */
size_t console_read(char *buf, size_t max);

/* Queue bytes for transmission. Blocks while the buffer is full. Single task. */
void console_write(const char *data, size_t len);

/* Busy-wait output for fatal errors, works with interrupts disabled. */
void console_write_polled(const char *str);

#endif
