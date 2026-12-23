/**
 * @file    heartbeat_pattern.c
 * @brief   Heartbeat LED pattern: which ticks the LED is on.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include "heartbeat_pattern.h"

bool heartbeat_pattern_is_on(uint32_t tick)
{
    return ((tick % HEARTBEAT_PATTERN_PERIOD_TICKS) <
            HEARTBEAT_PATTERN_ON_TICKS);
}
