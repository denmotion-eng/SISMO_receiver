/**
 * @file    test_heartbeat.c
 * @brief   Heartbeat pattern suite, and the fixed-width type and byte order
 *          assumptions the relay protocol will rely on.
 */

#include <stdint.h>

#include <zephyr/ztest.h>

#include "heartbeat_pattern.h"

ZTEST_SUITE(heartbeat, NULL, NULL, NULL, NULL, NULL);

ZTEST(heartbeat, test_on_ticks_per_period)
{
    uint32_t on_count = 0U;

    for (uint32_t tick = 0U; tick < HEARTBEAT_PATTERN_PERIOD_TICKS; tick++)
    {
        if (heartbeat_pattern_is_on(tick))
        {
            on_count++;
        }
    }

    zassert_equal(on_count, HEARTBEAT_PATTERN_ON_TICKS,
                  "wrong number of on ticks in one period");
}

ZTEST(heartbeat, test_on_at_period_start)
{
    zassert_true(heartbeat_pattern_is_on(0U), "off at tick 0");
    zassert_true(heartbeat_pattern_is_on(HEARTBEAT_PATTERN_PERIOD_TICKS),
                 "off at the start of the second period");
    zassert_false(heartbeat_pattern_is_on(HEARTBEAT_PATTERN_PERIOD_TICKS - 1U),
                  "on at the last tick of a period");
}

ZTEST(heartbeat, test_periodic)
{
    for (uint32_t tick = 0U; tick < (3U * HEARTBEAT_PATTERN_PERIOD_TICKS);
         tick++)
    {
        zassert_equal(heartbeat_pattern_is_on(tick),
                      heartbeat_pattern_is_on(tick +
                                              HEARTBEAT_PATTERN_PERIOD_TICKS),
                      "pattern not periodic at tick %u", tick);
    }
}

ZTEST(heartbeat, test_fixed_width_types)
{
    zassert_equal(sizeof(uint16_t), 2U, "uint16_t must be 2 bytes");
    zassert_equal(sizeof(uint32_t), 4U, "uint32_t must be 4 bytes");
    zassert_equal(sizeof(uint64_t), 8U, "uint64_t must be 8 bytes");
}

ZTEST(heartbeat, test_little_endian_host)
{
    const uint16_t value = 0x0201U;
    const uint8_t *bytes = (const uint8_t *)&value;

    /* Node frames are little-endian; host and target must agree. */
    zassert_equal(bytes[0], 0x01U, "host is not little-endian");
}
