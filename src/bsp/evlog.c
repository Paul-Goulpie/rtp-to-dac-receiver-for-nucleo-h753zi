#include "evlog.h"

#include "board.h"
#include "prof.h"

#define EV_COUNT 64u /* power of two */

prof_stat_t g_prof[PROF_COUNT];

static ev_t s_ring[EV_COUNT];
static volatile uint32_t s_head;

void ev_log_channel(ev_id_t id, uint32_t channel, uint32_t a, uint32_t b)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    s_ring[s_head % EV_COUNT] = (ev_t){
        .time_us = micros(), .a = a, .b = b, .id = (uint8_t)id, .channel = (uint8_t)channel,
    };
    s_head++;
    __set_PRIMASK(primask);
}

bool ev_next(uint32_t *cursor, ev_t *out)
{
    bool found = false;
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (s_head - *cursor > EV_COUNT) {
        *cursor = s_head - EV_COUNT;
    }
    if (*cursor != s_head) {
        *out = s_ring[*cursor % EV_COUNT];
        (*cursor)++;
        found = true;
    }
    __set_PRIMASK(primask);
    return found;
}
