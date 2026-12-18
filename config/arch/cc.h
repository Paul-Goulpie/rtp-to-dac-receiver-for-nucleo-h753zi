#ifndef LWIP_ARCH_CC_H
#define LWIP_ARCH_CC_H

#include <stdint.h>

#include "fault.h"

#define LWIP_PLATFORM_DIAG(x)
#define LWIP_PLATFORM_ASSERT(x) panic(x, __FILE__, __LINE__)

uint32_t app_random(void);
#define LWIP_RAND() app_random()

#endif
