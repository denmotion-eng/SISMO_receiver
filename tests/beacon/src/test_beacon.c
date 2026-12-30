/**
 * @file    test_beacon.c
 * @brief   SYNC_BEACON pure parts (beacon.c), checked against
 *          docs/timesync.md sections 2, 6 and 7.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "beacon.h"

#define SPAN    (1LL << 24)

/* D values to try: the spike's (-336 ms), around the 2^23 edges, large. */
static const int64_t s_d[] = {
    -11010LL, 0LL, 1LL, -1LL, (SPAN / 2) - 1, -(SPAN / 2), SPAN + 5LL,
    -(3LL * SPAN) - 77LL, 40000000000LL
};

/* Anchor times: the spike's, just before and after an RTC wrap (512 s),
 * three days in. */
static const uint64_t s_ctrl[] = {
    22603226ULL, 511999990ULL, 512000010ULL, 259200000123ULL
};

/* Report handling latencies, us. */
static const int64_t s_lat[] = { 0LL, 31LL, 700LL, 2684LL, 250000LL };

ZTEST(beacon, test_resolve_finds_d)
{
    size_t i;
    size_t j;
    size_t k;

    for (i = 0U; i < ARRAY_SIZE(s_d); i++)
    {
        uint32_t d24 = (uint32_t)(s_d[i] & (SPAN - 1));

        for (j = 0U; j < ARRAY_SIZE(s_ctrl); j++)
        {
            for (k = 0U; k < ARRAY_SIZE(s_lat); k++)
            {
                int64_t local = bc_ctrl_to_local_us(s_ctrl[j], s_d[i]) +
                                s_lat[k];

                if (local < 0)
                {
                    continue;   /* before the kernel started: impossible */
                }
                zassert_equal(bc_map_resolve(d24, s_ctrl[j], local), s_d[i],
                              "D %lld ctrl %llu lat %lld", s_d[i],
                              s_ctrl[j], s_lat[k]);
            }
        }
    }
}

ZTEST(beacon, test_ctrl_to_local)
{
    zassert_equal(bc_ctrl_to_local_us(1000ULL, 0), 1000);
    zassert_equal(bc_ctrl_to_local_us(1000ULL, 32768), 1001000);
    zassert_equal(bc_ctrl_to_local_us(20000ULL, -512), 20000 - 15625);
    /* one tick is 30.52 us: floored */
    zassert_equal(bc_ctrl_to_local_us(1000ULL, 1), 1030);
    zassert_equal(bc_ctrl_to_local_us(1000ULL, -1), 1000 - 31);
}

/* The local time of an anchor matches the kernel's reading of the same
 * tick: local ticks n read as floor(n * 15625 / 512) us. */
ZTEST(beacon, test_mapping_matches_tick_reading)
{
    const int64_t d = -11010LL;
    int64_t       n;

    for (n = 20000LL; n < 20000LL + 64LL; n++)
    {
        int64_t  ctrl_ticks = n - d;
        uint64_t ctrl_us    = (uint64_t)((ctrl_ticks * 15625LL) / 512LL);
        int64_t  kernel_us  = (n * 15625LL) / 512LL;
        int64_t  diff       = bc_ctrl_to_local_us(ctrl_us, d) - kernel_us;

        zassert_true((diff >= -1) && (diff <= 1), "tick %lld diff %lld", n,
                     diff);
    }
}

ZTEST(beacon, test_fresh)
{
    zassert_false(bc_fresh(BC_MIN_AGE_US - 1));
    zassert_true(bc_fresh(BC_MIN_AGE_US));
    zassert_true(bc_fresh(0));
    zassert_true(bc_fresh(30000));
    zassert_true(bc_fresh(BC_MAX_AGE_US));
    zassert_false(bc_fresh(BC_MAX_AGE_US + 1));
}

ZTEST(beacon, test_pack)
{
    static const uint8_t want[BC_PAYLOAD_LEN] = {
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,   /* time   */
        0x44, 0x33, 0x22, 0x11,                           /* seq    */
        0xCD, 0xAB,                                       /* event  */
        0x07,                                             /* epoch  */
        0x03,                                             /* flags  */
        0xEF, 0xBE, 0xAD, 0xDE                            /* boot   */
    };
    const bc_beacon_t b = {
        .central_time_us = 0x0102030405060708LL,
        .beacon_seq      = 0x11223344U,
        .event_counter   = 0xABCDU,
        .epoch           = 7U,
        .flags           = 3U,
        .boot_id         = 0xDEADBEEFU
    };
    uint8_t out[BC_PAYLOAD_LEN + 1U];

    (void)memset(out, 0x5A, sizeof(out));
    bc_pack(&b, out);
    zassert_mem_equal(out, want, BC_PAYLOAD_LEN);
    zassert_equal(out[BC_PAYLOAD_LEN], 0x5A, "wrote past the payload");
}

ZTEST(beacon, test_delay)
{
    zassert_equal(bc_delay_ms(0, 0U), 1000);
    zassert_equal(bc_delay_ms(999, 0U), 1);
    zassert_equal(bc_delay_ms(1000, 0U), 1000);
    zassert_equal(bc_delay_ms(0, 1U), 250);
    zassert_equal(bc_delay_ms(250, 1U), 1000);
    zassert_equal(bc_delay_ms(251, 1U), 999);
    zassert_equal(bc_delay_ms(900, 3U), 850);
    zassert_equal(bc_delay_ms(123456789, 2U), 1000 - 289);
}

/* The four slots never share a quarter second. */
ZTEST(beacon, test_slots_staggered)
{
    int64_t now = 4321;
    int64_t at[4];
    uint8_t s;

    for (s = 0U; s < 4U; s++)
    {
        at[s] = (now + bc_delay_ms(now, s)) % 1000;
    }
    zassert_equal(at[0], 0);
    zassert_equal(at[1], 250);
    zassert_equal(at[2], 500);
    zassert_equal(at[3], 750);
}

ZTEST_SUITE(beacon, NULL, NULL, NULL, NULL, NULL);
