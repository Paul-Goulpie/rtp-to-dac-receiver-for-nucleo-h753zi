#ifndef FAULT_H
#define FAULT_H

/* Print the reason on the debug UART, then stop (breakpoint if debugged). */
void panic(const char *what, const char *file, int line) __attribute__((noreturn));

#endif
