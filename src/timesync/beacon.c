/**
 * @file    beacon.c
 * @brief   SYNC_BEACON with anchor times: clock mapping, payload, schedule
 *          (step R6). See beacon.h.
 *
 * Ticks and us: 32768 / 1e6 = 512 / 15625, so ticks = us * 512 / 15625
 * and us = ticks * 15625 / 512. In 64 bits, us up to 2^54 (571 years) and
 * ticks up to 2^49 (544 years) stay in range.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <stddef.h>

#include "beacon.h"
#include "sismo_le.h"

#define BC_TICK_NUM     (512LL)     /* ticks = us * 512 / 15625 */
#define BC_TICK_DEN     (15625LL)
#define BC_RTC_SPAN     (1LL << BC_RTC_BITS)
#define BC_RTC_MASK     (BC_RTC_SPAN - 1LL)
#define BC_RTC_HALF     (1LL << (BC_RTC_BITS - 1U))

/* Floor of a / b for b > 0 (C division truncates towards zero). */
static int64_t prv_floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;

    if (((a % b) != 0) && (a < 0))
    {
        q--;
    }
    return q;
}

static int64_t prv_us_to_ticks(int64_t us)
{
    return prv_floor_div(us * BC_TICK_NUM, BC_TICK_DEN);
}

int64_t bc_map_resolve(uint32_t d24, uint64_t ctrl_us, int64_t local_now_us)
{
    int64_t est = prv_us_to_ticks(local_now_us) -
                  prv_us_to_ticks((int64_t)ctrl_us);
    int64_t m   = ((int64_t)d24 - est) & BC_RTC_MASK;

    if (m >= BC_RTC_HALF)
    {
        m -= BC_RTC_SPAN;
    }
    return est + m;
}

int64_t bc_ctrl_to_local_us(uint64_t ctrl_us, int64_t d_ticks)
{
    return (int64_t)ctrl_us +
           prv_floor_div(d_ticks * BC_TICK_DEN, BC_TICK_NUM);
}

bool bc_fresh(int64_t age_us)
{
    return (age_us >= BC_MIN_AGE_US) && (age_us <= BC_MAX_AGE_US);
}

void bc_pack(const bc_beacon_t *b, uint8_t *out)
{
    if ((b == NULL) || (out == NULL))
    {
        return;
    }
    le_put_i64(&out[0], b->central_time_us);
    le_put_u32(&out[8], b->beacon_seq);
    le_put_u16(&out[12], b->event_counter);
    out[14] = b->epoch;
    out[15] = b->flags;
    le_put_u32(&out[16], b->boot_id);
}

int32_t bc_delay_ms(int64_t now_ms, uint8_t slot)
{
    int64_t phase = ((int64_t)slot * BC_STAGGER_MS) % BC_PERIOD_MS;
    int64_t r     = (now_ms - phase) % BC_PERIOD_MS;

    if (r < 0)
    {
        r += BC_PERIOD_MS;
    }
    return (int32_t)(BC_PERIOD_MS - r);
}
