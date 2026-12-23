/**
 * @file    main.c
 * @brief   SISMO receiver firmware entry point.
 *
 * Step R1: skeleton. Logs over the USB CDC-ACM console (board_cdc_acm_uart)
 * and blinks the heartbeat LED. One "alive" line every
 * CONFIG_SISMO_STATUS_PERIOD_S seconds.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_version.h>

#include "heartbeat.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/** Main loop ticks between two status lines. */
#define MAIN_STATUS_EVERY_TICKS \
    (((uint32_t)CONFIG_SISMO_STATUS_PERIOD_S * 1000U) / \
     (uint32_t)CONFIG_SISMO_HEARTBEAT_TICK_MS)

BUILD_ASSERT(MAIN_STATUS_EVERY_TICKS > 0U,
             "status period shorter than one heartbeat tick");

int main(void)
{
    uint32_t ticks  = 0U;
    bool     led_ok = true;
    int32_t  rc     = heartbeat_init();
    /* Absolute deadline of the next tick: the loop period does not drift
     * with the loop's own run time or with per-sleep tick rounding. */
    int64_t  next_ms = k_uptime_get();

    LOG_INF("SISMO receiver %s (%s)", APP_VERSION_STRING, CONFIG_BOARD);

    if (rc != 0)
    {
        LOG_ERR("heartbeat LED init failed (%d)", rc);
        led_ok = false;
    }

    for (;;)
    {
        if (led_ok)
        {
            rc = heartbeat_tick();
            if (rc != 0)
            {
                LOG_ERR("heartbeat LED write failed (%d)", rc);
                led_ok = false;
            }
        }

        ticks++;
        if (ticks >= MAIN_STATUS_EVERY_TICKS)
        {
            ticks = 0U;
            LOG_INF("alive, uptime %u s",
                    (uint32_t)(k_uptime_get() / 1000));
        }

        next_ms += (int64_t)CONFIG_SISMO_HEARTBEAT_TICK_MS;
        (void)k_sleep(K_TIMEOUT_ABS_MS(next_ms));
    }

    return 0;
}
