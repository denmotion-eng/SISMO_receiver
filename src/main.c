/**
 * @file    main.c
 * @brief   SISMO receiver firmware entry point.
 *
 * Blinks the heartbeat LED (step R1). BLE central of one SISMO node (step
 * R3, central.c). USB relay to the host on the first CDC-ACM port, log on
 * the second (step R4, relay.c). One status line every
 * CONFIG_SISMO_STATUS_PERIOD_S seconds, with the link and relay counters.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <app_version.h>

#include "central.h"
#include "heartbeat.h"
#include "relay.h"
#include "sync_pulse.h"
#include "timesync.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

static void prv_status_log(void)
{
    central_stats_t s;
    relay_stats_t   r;
    uint32_t        ready = 0U;
    uint8_t         slot;

    LOG_INF("alive, uptime %u s, %u connections so far",
            (uint32_t)(k_uptime_get() / 1000), central_connect_count());
    for (slot = 0U; slot < (uint8_t)NT_SLOTS; slot++)
    {
        if (central_get_stats(slot, &s) && s.ready)
        {
            ready++;
            LOG_INF("slot %u node %u: %u responses, preview %u events %u B "
                    "(%u lost), bulk %u events %u B, %u bad frames, %u beacons "
                    "(%u skipped)",
                    (uint32_t)slot, (uint32_t)s.node_id, s.responses,
                    s.preview_events, s.preview_bytes, s.preview_gaps,
                    s.bulk_events, s.bulk_bytes, s.bad_frames, s.beacons,
                    s.beacon_skips);
        }
    }
    if (ready == 0U)
    {
        LOG_INF("no node ready");
    }
    relay_get_stats(&r);
    LOG_INF("relay: host %u frames (%u bad), %u to nodes, %u answered here; "
            "%u events forwarded, dropped: preview %u, bulk %u, "
            "responses %u", r.host_frames, r.host_bad, r.to_node,
            r.relay_answers, r.events_forwarded, r.preview_dropped,
            r.bulk_dropped, r.responses_dropped);
}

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

    /* The clock before USB: the relay answers R_SET_TIME from it. */
    ts_init();

    /* USB first: the log port comes up with the relay port. */
    rc = relay_init();
    if (rc != 0)
    {
        LOG_ERR("USB relay init failed (%d)", rc);
    }

    rc = central_init(relay_central_cb());
    if (rc != 0)
    {
        LOG_ERR("BLE central init failed (%d)", rc);
    }

#if defined(CONFIG_SISMO_SYNC_PULSE)
    rc = sync_pulse_init();
    if (rc != 0)
    {
        LOG_ERR("sync pulse init failed (%d)", rc);
    }
#endif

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
            prv_status_log();
        }

        next_ms += (int64_t)CONFIG_SISMO_HEARTBEAT_TICK_MS;
        (void)k_sleep(K_TIMEOUT_ABS_MS(next_ms));
    }

    return 0;
}
