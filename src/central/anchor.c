/**
 * @file    anchor.c
 * @brief   Connection anchor points (step R6, sync method D). See anchor.h.
 *
 * Adapted from the NCS v3.4.3 sample samples/bluetooth/conn_time_sync
 * (src/central.c, on_vs_evt() and central_start(); the two-counter read of
 * src/controller_time_nrf52.c rtc_config(); LicenseRef-Nordic-5-Clause).
 * The reports come in the Bluetooth RX thread, one per connection event
 * per link (about 33/s per link at 30 ms).
 *
 * Controller to local clock (beacon.h): the controller's RTC0 and the
 * kernel's RTC1 count the same 32.768 kHz clock. anchor_init() reads RTC0
 * before and after the kernel's tick count, interrupts locked: if RTC0 did
 * not move, both were read in the same tick and their difference, mod
 * 2^24, is exact. The first report resolves the rest (bc_map_resolve()).
 *
 * Spike (TS-8, CONFIG_SISMO_ANCHOR_SPIKE_LOG): the anchor of every event
 * whose counter is a multiple of 32 is logged with its local time and age,
 * so the node's log of the same events can be matched offline.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>

#include <bluetooth/hci_vs_sdc.h>
#include <hal/nrf_rtc.h>

#include "anchor.h"
#include "beacon.h"
#include "timesync.h"

LOG_MODULE_REGISTER(anchor, LOG_LEVEL_INF);

/* Spike log: one event in 32 (about 1 s at 30 ms). */
#define ANCHOR_SPIKE_EVERY  (32U)
/* Tries at the same-tick read (each takes a few us of a 30.5 us tick). */
#define ANCHOR_D24_TRIES    (10U)
#define ANCHOR_RTC_MASK     ((1UL << BC_RTC_BITS) - 1UL)

typedef struct
{
    bool     valid;
    uint16_t counter;
    int64_t  local_us;
} anchor_last_t;

static struct k_spinlock s_lock;
static anchor_last_t     s_last[CONFIG_BT_MAX_CONN];
static bool              s_d24_ok;
static uint32_t          s_d24;
static bool              s_d_ok;      /* under s_lock */
static int64_t           s_d_ticks;   /* under s_lock */

/* (kernel ticks - RTC0) mod 2^24, read in one tick. */
static bool prv_read_d24(uint32_t *d24)
{
    uint32_t i;

    for (i = 0U; i < ANCHOR_D24_TRIES; i++)
    {
        unsigned int key = irq_lock();
        uint32_t     a   = nrf_rtc_counter_get(NRF_RTC0);
        int64_t      u   = k_uptime_ticks();
        uint32_t     b   = nrf_rtc_counter_get(NRF_RTC0);

        irq_unlock(key);
        if (a == b)
        {
            *d24 = ((uint32_t)u - a) & ANCHOR_RTC_MASK;
            return true;
        }
    }
    return false;
}

static bool prv_on_vs_evt(struct net_buf_simple *buf)
{
    const sdc_hci_subevent_vs_conn_anchor_point_update_report_t *evt;
    const uint8_t   *sub;
    struct bt_conn  *conn;
    uint8_t          idx;
    int64_t          now;
    int64_t          local = 0;
    bool             first = false;
    k_spinlock_key_t key;

    sub = net_buf_simple_pull_mem(buf, sizeof(*sub));
    if (*sub != (uint8_t)SDC_HCI_SUBEVENT_VS_CONN_ANCHOR_POINT_UPDATE_REPORT)
    {
        return false;   /* not ours */
    }
    evt  = (const void *)buf->data;
    now  = ts_local_us();
    conn = bt_hci_conn_lookup_handle(evt->conn_handle);
    if (conn == NULL)
    {
        return true;
    }
    idx = bt_conn_index(conn);
    bt_conn_unref(conn);
    if ((idx >= (uint8_t)CONFIG_BT_MAX_CONN) || !s_d24_ok)
    {
        return true;
    }

    key = k_spin_lock(&s_lock);
    if (!s_d_ok)
    {
        s_d_ticks = bc_map_resolve(s_d24, evt->anchor_point_us, now);
        s_d_ok    = true;
        first     = true;
    }
    local  = bc_ctrl_to_local_us(evt->anchor_point_us, s_d_ticks);
    s_last[idx].valid    = true;
    s_last[idx].counter  = evt->event_counter;
    s_last[idx].local_us = local;
    k_spin_unlock(&s_lock, key);

    if (first)
    {
        LOG_INF("controller clock: local = controller %+lld ticks "
                "(first report %lld us old)", (long long)s_d_ticks,
                (long long)(now - local));
    }
    if (IS_ENABLED(CONFIG_SISMO_ANCHOR_SPIKE_LOG) &&
        ((evt->event_counter % ANCHOR_SPIKE_EVERY) == 0U))
    {
        LOG_INF("AP conn %u ev %u anchor %llu local %lld age %lld",
                (unsigned int)idx,
                (unsigned int)evt->event_counter,
                (unsigned long long)evt->anchor_point_us,
                (long long)local, (long long)(now - local));
    }
    return true;
}

int32_t anchor_init(void)
{
    sdc_hci_cmd_vs_conn_anchor_point_update_event_report_enable_t en = {
        .enable = true
    };
    int rc;

    s_d24_ok = prv_read_d24(&s_d24);
    if (!s_d24_ok)
    {
        LOG_ERR("controller and kernel clocks not read in one tick");
        return -EIO;
    }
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
    LOG_INF("anchor point reports on, clock offset low bits %u ticks",
            (unsigned int)s_d24);
    return 0;
}

bool anchor_last(uint8_t conn_index, uint16_t *event_counter,
                 int64_t *local_us)
{
    k_spinlock_key_t key;
    bool             ok = false;

    if ((conn_index >= (uint8_t)CONFIG_BT_MAX_CONN) ||
        (event_counter == NULL) || (local_us == NULL))
    {
        return false;
    }
    key = k_spin_lock(&s_lock);
    if (s_last[conn_index].valid)
    {
        *event_counter = s_last[conn_index].counter;
        *local_us      = s_last[conn_index].local_us;
        ok             = true;
    }
    k_spin_unlock(&s_lock, key);
    return ok;
}

void anchor_forget(uint8_t conn_index)
{
    k_spinlock_key_t key;

    if (conn_index >= (uint8_t)CONFIG_BT_MAX_CONN)
    {
        return;
    }
    key = k_spin_lock(&s_lock);
    s_last[conn_index].valid = false;
    k_spin_unlock(&s_lock, key);
}
