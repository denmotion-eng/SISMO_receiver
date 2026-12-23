/**
 * @file    heartbeat_pattern.h
 * @brief   Heartbeat LED pattern: which ticks the LED is on.
 *
 * Pure logic, no Zephyr dependency, so it is host-tested on native_sim
 * (tests/heartbeat).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef HEARTBEAT_PATTERN_H
#define HEARTBEAT_PATTERN_H

#include <stdbool.h>
#include <stdint.h>

/** Pattern period in ticks (10 ticks of 100 ms: one beat per second). */
#define HEARTBEAT_PATTERN_PERIOD_TICKS  (10U)

/** Ticks the LED is on at the start of each period (100 ms flash). */
#define HEARTBEAT_PATTERN_ON_TICKS      (1U)

/**
 * @brief  Tell whether the heartbeat LED is on at a given tick.
 *
 * @param[in] tick  Tick counter since start; wraps without a glitch only at
 *                  multiples of the period, which is acceptable for an LED.
 *
 * @return true if the LED is on at this tick.
 */
bool heartbeat_pattern_is_on(uint32_t tick);

#endif /* HEARTBEAT_PATTERN_H */
