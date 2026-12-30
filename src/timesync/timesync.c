/**
 * @file    timesync.c
 * @brief   The receiver clock in the firmware (step R6). See timesync.h.
 *
 * The clock (rclock.c) is called from the relay thread (R_SET_TIME,
 * R_GET_TIME, R_GET_STATUS), the system work queue (the tick) and the
 * Bluetooth threads (recording state, from the central), so a mutex guards
 * it. Every change of clock_state, time_source or
 * hold_flags is logged, for the bench.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "timesync.h"

LOG_MODULE_REGISTER(timesync, LOG_LEVEL_INF);

/* rc_tick(): GPS lost after RC_T_GPS_US without a usable sample. */
#define TS_TICK_MS      (1000)

static K_MUTEX_DEFINE(s_mtx);   /* s_clk, s_seen_* */
static rc_clock_t s_clk;
static uint8_t    s_seen_state;
static uint8_t    s_seen_source;
static uint8_t    s_seen_hold;
static uint8_t    s_seen_epoch;

static void prv_tick(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(s_tick, prv_tick);

/* Under s_mtx: log what changed since the last call. */
static void prv_log_change(int64_t t_us)
{
    rc_info_t i;
    uint8_t   ep = rc_epoch(&s_clk);

    rc_get_info(&s_clk, t_us, &i);
    if ((i.clock_state == s_seen_state) && (i.time_source == s_seen_source) &&
        (i.hold_flags == s_seen_hold) && (ep == s_seen_epoch))
    {
        return;
    }
    LOG_INF("clock: state %u source %u hold 0x%02x epoch %u, rate %d ppb, "
            "last offset %d us",
            (unsigned int)i.clock_state, (unsigned int)i.time_source,
            (unsigned int)i.hold_flags, (unsigned int)ep, (int)i.rate_ppb,
            (int)i.last_offset_us);
    s_seen_state  = i.clock_state;
    s_seen_source = i.time_source;
    s_seen_hold   = i.hold_flags;
    s_seen_epoch  = ep;
}

static void prv_tick(struct k_work *w)
{
    int64_t t = ts_local_us();

    (void)w;
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    rc_tick(&s_clk, t);
    prv_log_change(t);
    (void)k_mutex_unlock(&s_mtx);
    (void)k_work_reschedule(&s_tick, K_MSEC(TS_TICK_MS));
}

void ts_init(void)
{
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    rc_init(&s_clk);
    s_seen_state  = RC_ST_NOT_SET;
    s_seen_source = RC_SRC_NONE;
    s_seen_hold   = 0U;
    s_seen_epoch  = rc_epoch(&s_clk);
    (void)k_mutex_unlock(&s_mtx);
    (void)k_work_reschedule(&s_tick, K_MSEC(TS_TICK_MS));
}

int64_t ts_local_us(void)
{
    return (int64_t)k_ticks_to_us_floor64((uint64_t)k_uptime_ticks());
}

rc_result_t ts_set_time(int64_t t_arr_us, int64_t utc_us, uint8_t mode,
                        const rc_gps_q_t *q, rc_set_rsp_t *rsp)
{
    rc_result_t r;

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    r = rc_set_time(&s_clk, t_arr_us, utc_us, mode, q, rsp);
    prv_log_change(t_arr_us);
    (void)k_mutex_unlock(&s_mtx);
    return r;
}

void ts_set_recording(bool recording)
{
    int64_t t = ts_local_us();

    LOG_INF("clock: %s", recording ? "a node records" : "no node records");
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    rc_set_recording(&s_clk, t, recording);
    prv_log_change(t);
    (void)k_mutex_unlock(&s_mtx);
}

void ts_get_info(rc_info_t *out)
{
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    rc_get_info(&s_clk, ts_local_us(), out);
    (void)k_mutex_unlock(&s_mtx);
}

uint8_t ts_clock_state(void)
{
    rc_info_t i;

    ts_get_info(&i);
    return i.clock_state;
}

bool ts_beacon(int64_t t_us, int64_t *utc_us, uint8_t *epoch, uint8_t *flags)
{
    bool on;

    if ((utc_us == NULL) || (epoch == NULL) || (flags == NULL))
    {
        return false;
    }
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    on = rc_beacons_on(&s_clk);
    if (on)
    {
        *utc_us = rc_utc(&s_clk, t_us);
        *epoch  = rc_epoch(&s_clk);
        *flags  = rc_beacon_flags(&s_clk);
    }
    (void)k_mutex_unlock(&s_mtx);
    return on;
}
