/**
 * @file    heartbeat.c
 * @brief   Heartbeat LED (devicetree alias heartbeat-led).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/gpio.h>

#include "heartbeat.h"
#include "heartbeat_pattern.h"

#if !DT_NODE_EXISTS(DT_ALIAS(heartbeat_led))
#error "devicetree alias heartbeat-led is missing (boards/<board>.overlay)"
#endif

static const struct gpio_dt_spec g_led =
    GPIO_DT_SPEC_GET(DT_ALIAS(heartbeat_led), gpios);

static uint32_t g_tick = 0U;

int32_t heartbeat_init(void)
{
    int32_t rc = -ENODEV;

    if (gpio_is_ready_dt(&g_led))
    {
        rc = (int32_t)gpio_pin_configure_dt(&g_led, GPIO_OUTPUT_INACTIVE);
    }

    return rc;
}

int32_t heartbeat_tick(void)
{
    bool    on = heartbeat_pattern_is_on(g_tick);
    int32_t rc = (int32_t)gpio_pin_set_dt(&g_led, on ? 1 : 0);

    g_tick++;

    return rc;
}
