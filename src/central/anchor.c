/**
 * @file    anchor.c
 * @brief   Connection anchor points (step R6, sync method D). See anchor.h.
 *
 * Adapted from the NCS v3.4.3 sample samples/bluetooth/conn_time_sync
 * (src/central.c, on_vs_evt() and central_start(); LicenseRef-Nordic-5-
 * Clause). The reports come in the Bluetooth RX thread, one per connection
 * event per link (about 33/s per link at 30 ms).
 *
 * Spike (TS-8, CONFIG_SISMO_ANCHOR_SPIKE_LOG): the anchor of every event
 * whose counter is a multiple of 32 is logged, so the node's log of the
 * same events can be matched offline.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>

#include <bluetooth/hci_vs_sdc.h>

#include "anchor.h"
#include "timesync.h"

LOG_MODULE_REGISTER(anchor, LOG_LEVEL_INF);

/* Spike log: one event in 32 (about 1 s at 30 ms). */
#define ANCHOR_SPIKE_EVERY  (32U)

typedef struct
{
    bool     valid;
    uint16_t counter;
    uint64_t anchor_us;
} anchor_last_t;

static struct k_spinlock s_lock;
static anchor_last_t     s_last[CONFIG_BT_MAX_CONN];

static bool prv_on_vs_evt(struct net_buf_simple *buf)
{
    const sdc_hci_subevent_vs_conn_anchor_point_update_report_t *evt;
    const uint8_t   *sub;
    struct bt_conn  *conn;
    uint8_t          idx;
    k_spinlock_key_t key;

    sub = net_buf_simple_pull_mem(buf, sizeof(*sub));
    if (*sub != (uint8_t)SDC_HCI_SUBEVENT_VS_CONN_ANCHOR_POINT_UPDATE_REPORT)
    {
        return false;   /* not ours */
    }
    evt  = (const void *)buf->data;
    conn = bt_hci_conn_lookup_handle(evt->conn_handle);
    if (conn == NULL)
    {
        return true;
    }
    idx = bt_conn_index(conn);
    bt_conn_unref(conn);
    if (idx >= (uint8_t)CONFIG_BT_MAX_CONN)
    {
        return true;
    }

    key = k_spin_lock(&s_lock);
    s_last[idx].valid     = true;
    s_last[idx].counter   = evt->event_counter;
    s_last[idx].anchor_us = evt->anchor_point_us;
    k_spin_unlock(&s_lock, key);

    if (IS_ENABLED(CONFIG_SISMO_ANCHOR_SPIKE_LOG) &&
        ((evt->event_counter % ANCHOR_SPIKE_EVERY) == 0U))
    {
        LOG_INF("AP conn %u ev %u anchor %llu local %lld",
                (unsigned int)idx,
                (unsigned int)evt->event_counter,
                (unsigned long long)evt->anchor_point_us,
                (long long)ts_local_us());
    }
    return true;
}

int32_t anchor_init(void)
{
    sdc_hci_cmd_vs_conn_anchor_point_update_event_report_enable_t en = {
        .enable = true
    };
    int rc;

    rc = bt_hci_register_vnd_evt_cb(prv_on_vs_evt);
    if (rc != 0)
    {
        LOG_ERR("vendor event callback not registered (%d)", rc);
        return (int32_t)rc;
    }
    rc = hci_vs_sdc_conn_anchor_point_update_event_report_enable(&en);
    if (rc != 0)
    {
        LOG_ERR("anchor point reports not enabled (%d)", rc);
        return (int32_t)rc;
    }
    LOG_INF("anchor point reports on");
    return 0;
}

bool anchor_last(uint8_t conn_index, uint16_t *event_counter,
                 uint64_t *anchor_us)
{
    k_spinlock_key_t key;
    bool             ok = false;

    if ((conn_index >= (uint8_t)CONFIG_BT_MAX_CONN) ||
        (event_counter == NULL) || (anchor_us == NULL))
    {
        return false;
    }
    key = k_spin_lock(&s_lock);
    if (s_last[conn_index].valid)
    {
        *event_counter = s_last[conn_index].counter;
        *anchor_us     = s_last[conn_index].anchor_us;
        ok             = true;
    }
    k_spin_unlock(&s_lock, key);
    return ok;
}
