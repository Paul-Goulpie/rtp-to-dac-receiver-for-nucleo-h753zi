#include "FreeRTOS.h"
#include "task.h"

#include "audio_out.h"
#include "board.h"
#include "clock_cal.h"
#include "console.h"
#include "evlog.h"
#include "net.h"
#include "shell.h"
#include "web_server.h"

/* Read by the OpenOCD FreeRTOS support (removed from recent kernels) */
__attribute__((used)) const int uxTopUsedPriority = configMAX_PRIORITIES - 1;

int main(void)
{
    board_init();
    console_init();
    ev_log(EV_BOOT, 0, 0);

    clock_cal_init();
    audio_init(); /* silence is already playing from here */
    net_init();
    shell_init();
#if WEB_ENABLED
    web_init();
#endif

    vTaskStartScheduler();
    return 0; /* not reached */
}
