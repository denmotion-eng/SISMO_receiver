/**
 * @file    test_node_table.c
 * @brief   Node table logic (node_table.c), checked against
 *          docs/relay_protocol.md sections 4.4, 5 and 6.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "node_table.h"
#include "proto_defs.h"

static const uint8_t s_a1[6] = { 1, 2, 3, 4, 5, 6 };
static const uint8_t s_a2[6] = { 9, 9, 9, 9, 9, 9 };

/* ---- Node list --------------------------------------------------------- */

ZTEST_SUITE(node_list, NULL, NULL, NULL, NULL, NULL);

ZTEST(node_list, test_empty_means_any)
{
    nt_list_t l = { 0 };

    zassert_true(nt_list_allows(&l, 1U), "1");
    zassert_true(nt_list_allows(&l, 254U), "254");
    zassert_false(nt_list_allows(&l, 0U), "0 never");
    zassert_false(nt_list_allows(&l, 255U), "255 never");
}

ZTEST(node_list, test_listed_only)
{
    static const uint8_t ids[] = { 3, 7 };
    nt_list_t l = { 0 };

    zassert_equal(nt_list_set(&l, ids, 2U), 0, "set");
    zassert_true(nt_list_allows(&l, 3U), "3");
    zassert_true(nt_list_allows(&l, 7U), "7");
    zassert_false(nt_list_allows(&l, 1U), "1 not listed");
}

ZTEST(node_list, test_set_rejects)
{
    static const uint8_t zero[]  = { 3, 0 };
    static const uint8_t ff[]    = { 255 };
    static const uint8_t twice[] = { 3, 3 };
    static const uint8_t nine[]  = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    static const uint8_t keep[]  = { 5 };
    nt_list_t l = { 0 };

    zassert_equal(nt_list_set(&l, keep, 1U), 0, "set");
    zassert_equal(nt_list_set(&l, zero, 2U), -EINVAL, "id 0");
    zassert_equal(nt_list_set(&l, ff, 1U), -EINVAL, "id 255");
    zassert_equal(nt_list_set(&l, twice, 2U), -EINVAL, "twice");
    zassert_equal(nt_list_set(&l, nine, 9U), -EINVAL, "9 ids");
    zassert_equal(l.count, 1U, "unchanged");
    zassert_equal(l.id[0], 5U, "unchanged id");
    zassert_equal(nt_list_set(&l, NULL, 0U), 0, "clear");
    zassert_equal(l.count, 0U, "cleared");
}

ZTEST(node_list, test_store_load)
{
    static const uint8_t ids[] = { 1, 2, 4 };
    static const uint8_t bad[] = { 2, 1 };
    nt_list_t a = { 0 };
    nt_list_t b = { 0 };
    uint8_t   buf[16];
    size_t    n;

    (void)nt_list_set(&a, ids, 3U);
    n = nt_list_store(&a, buf, sizeof(buf));
    zassert_equal(n, 4U, "stored length");
    zassert_equal(nt_list_load(&b, buf, n), 0, "load");
    zassert_equal(b.count, 3U, "count");
    zassert_mem_equal(b.id, ids, 3U, "ids");
    zassert_equal(nt_list_load(&b, bad, sizeof(bad)), -EINVAL, "short");
    zassert_equal(b.count, 0U, "bad load leaves it empty (any node)");
    zassert_equal(nt_list_store(&a, buf, 3U), 0U, "no room");
}

/* ---- Duplicates -------------------------------------------------------- */

ZTEST_SUITE(dups, NULL, NULL, NULL, NULL, NULL);

ZTEST(dups, test_seen_refresh_expire)
{
    nt_dups_t d;
    nt_dup_t  out[NT_DUP_MAX];

    nt_dups_init(&d);
    nt_dup_seen(&d, 1U, s_a1, 1U, 1000U);
    nt_dup_seen(&d, 1U, s_a1, 1U, 30000U);   /* refresh, same entry */
    zassert_equal(nt_dup_list(&d, out, NT_DUP_MAX), 1U, "one entry");
    zassert_equal(out[0].node_id, 1U, "node");
    nt_dup_expire(&d, 30000U + NT_DUP_KEEP_MS - 1U);
    zassert_equal(nt_dup_list(&d, out, NT_DUP_MAX), 1U, "kept 60 s");
    nt_dup_expire(&d, 30000U + NT_DUP_KEEP_MS);
    zassert_equal(nt_dup_list(&d, out, NT_DUP_MAX), 0U, "expired");
}

ZTEST(dups, test_full_replaces_oldest)
{
    nt_dups_t d;
    nt_dup_t  out[NT_DUP_MAX];
    uint8_t   a[6] = { 0 };
    uint32_t  i;
    bool      first_gone = true;

    nt_dups_init(&d);
    for (i = 0U; i < NT_DUP_MAX; i++)
    {
        a[0] = (uint8_t)i;
        nt_dup_seen(&d, (uint8_t)(i + 1U), a, 1U, 100U * (i + 1U));
    }
    nt_dup_seen(&d, 9U, s_a2, 1U, 1000U);
    zassert_equal(nt_dup_list(&d, out, NT_DUP_MAX), NT_DUP_MAX, "full");
    for (i = 0U; i < NT_DUP_MAX; i++)
    {
        if (out[i].node_id == 1U)
        {
            first_gone = false;
        }
    }
    zassert_true(first_gone, "oldest replaced");
}

ZTEST(dups, test_forget)
{
    nt_dups_t d;
    nt_dup_t  out[NT_DUP_MAX];

    nt_dups_init(&d);
    nt_dup_seen(&d, 1U, s_a1, 1U, 0U);
    nt_dup_seen(&d, 2U, s_a2, 1U, 0U);
    nt_dup_forget(&d, s_a1, 0U);   /* other address type: not the same */
    zassert_equal(nt_dup_list(&d, out, NT_DUP_MAX), 2U, "type differs");
    nt_dup_forget(&d, s_a1, 1U);
    zassert_equal(nt_dup_list(&d, out, NT_DUP_MAX), 1U, "forgotten");
    zassert_equal(out[0].node_id, 2U, "other kept");
}

/* ---- Seen once per scan ------------------------------------------------ */

ZTEST_SUITE(seen, NULL, NULL, NULL, NULL, NULL);

ZTEST(seen, test_once_per_scan)
{
    nt_seen_t s;

    nt_seen_reset(&s);
    zassert_true(nt_seen_first(&s, s_a1, 1U), "first");
    zassert_false(nt_seen_first(&s, s_a1, 1U), "again");
    zassert_true(nt_seen_first(&s, s_a2, 1U), "another");
    nt_seen_reset(&s);
    zassert_true(nt_seen_first(&s, s_a1, 1U), "new scan");
}

ZTEST(seen, test_full_keeps_reporting)
{
    nt_seen_t s;
    uint8_t   a[6] = { 0 };
    uint32_t  i;

    nt_seen_reset(&s);
    for (i = 0U; i < (NT_SEEN_MAX + 3U); i++)
    {
        a[0] = (uint8_t)i;
        zassert_true(nt_seen_first(&s, a, 1U), "device %u", i);
    }
    a[0] = (uint8_t)(NT_SEEN_MAX + 2U);
    zassert_false(nt_seen_first(&s, a, 1U), "latest remembered");
}

/* ---- Interval policy --------------------------------------------------- */

ZTEST_SUITE(interval, NULL, NULL, NULL, NULL, NULL);

ZTEST(interval, test_param_requests)
{
    zassert_true(nt_accept_param_req(0U, 3U), "no download");
    zassert_true(nt_accept_param_req(3U, 3U), "the downloader");
    zassert_false(nt_accept_param_req(3U, 4U), "another node");
}

ZTEST(interval, test_interval_for)
{
    uint16_t lo = 0U;
    uint16_t hi = 0U;

    nt_interval_for(3U, &lo, &hi);
    zassert_equal(lo, NT_ITV_OTHER, "during download");
    zassert_equal(hi, NT_ITV_OTHER, "during download");
    nt_interval_for(0U, &lo, &hi);
    zassert_equal(lo, 12U, "15 ms");
    zassert_equal(hi, 24U, "30 ms");
}

/* ---- Wheel check ------------------------------------------------------- */

ZTEST_SUITE(wheel, NULL, NULL, NULL, NULL, NULL);

ZTEST(wheel, test_clash)
{
    const nt_wheel_t n[3] = {{1U, 1U}, {2U, 2U}, {3U, 0U}};

    zassert_equal(nt_wheel_clash(n, 3U, 4U, 2U), 2U, "FR taken by 2");
    zassert_equal(nt_wheel_clash(n, 3U, 4U, 3U), 0U, "RL free");
    zassert_equal(nt_wheel_clash(n, 3U, 2U, 2U), 0U, "own entry skipped");
    zassert_equal(nt_wheel_clash(n, 3U, 4U, 0U), 0U, "unset: no check");
    zassert_equal(nt_wheel_clash(n, 3U, 4U, 5U), 0U, "out of range");
    zassert_equal(nt_wheel_clash(n, 0U, 4U, 1U), 0U, "no others");
    zassert_equal(nt_wheel_clash(NULL, 3U, 4U, 1U), 0U, "NULL");
}

/* ---- Recording state and node sync (step R6) --------------------------- */

ZTEST_SUITE(recording, NULL, NULL, NULL, NULL, NULL);

ZTEST(recording, test_any_and_changes)
{
    nt_rec_t r;

    nt_rec_init(&r);
    zassert_false(nt_rec_any(&r), "none at start");
    zassert_true(nt_rec_set(&r, 1U, true), "first recording: changed");
    zassert_false(nt_rec_set(&r, 1U, true), "again: no change");
    zassert_false(nt_rec_set(&r, 2U, true), "second: still any");
    zassert_false(nt_rec_set(&r, 1U, false), "one stops: still any");
    zassert_true(nt_rec_any(&r), "node 2 records");
    zassert_true(nt_rec_set(&r, 2U, false), "last stops: changed");
    zassert_false(nt_rec_any(&r), "none");
    zassert_false(nt_rec_set(&r, 3U, false), "idle node: no change");
    zassert_false(nt_rec_set(&r, 0U, true), "node_id 0 ignored");
    zassert_false(nt_rec_any(&r), "still none");
}

ZTEST(recording, test_full_table)
{
    nt_rec_t r;
    uint8_t  i;

    nt_rec_init(&r);
    for (i = 1U; i <= NT_REC_MAX; i++)
    {
        (void)nt_rec_set(&r, i, true);
    }
    (void)nt_rec_set(&r, 200U, true);   /* no room: not kept */
    for (i = 1U; i <= NT_REC_MAX; i++)
    {
        (void)nt_rec_set(&r, i, false);
    }
    zassert_false(nt_rec_any(&r), "the 9th never took an entry");
}

ZTEST(recording, test_from_response)
{
    static const uint8_t st_idle[] = { 0U, 0, 0, 0, 0 };
    static const uint8_t st_rec[]  = { 1U };
    static const uint8_t st_wait[] = { 2U };
    static const uint8_t st_dl[]   = { 3U };
    bool rec = false;

    zassert_true(nt_rec_from_response(PROTO_CMD_REC_STATUS, PROTO_ST_OK,
                                      st_rec, 1U, &rec) && rec, "1 records");
    zassert_true(nt_rec_from_response(PROTO_CMD_REC_STATUS, PROTO_ST_OK,
                                      st_wait, 1U, &rec) && rec, "2 waits");
    zassert_true(nt_rec_from_response(PROTO_CMD_REC_STATUS, PROTO_ST_OK,
                                      st_idle, 5U, &rec) && !rec, "0 idle");
    zassert_true(nt_rec_from_response(PROTO_CMD_REC_STATUS, PROTO_ST_OK,
                                      st_dl, 1U, &rec) && !rec,
                 "3 downloading is not recording");
    {
        static const uint8_t st_dfu[1] = { 4U };   /* node protocol 4 */

        zassert_true(nt_rec_from_response(PROTO_CMD_REC_STATUS, PROTO_ST_OK,
                                          st_dfu, 1U, &rec) && !rec,
                     "4 DFU mode is not recording");
    }
    zassert_false(nt_rec_from_response(PROTO_CMD_REC_STATUS, PROTO_ST_OK,
                                       st_rec, 0U, &rec), "no payload");
    zassert_false(nt_rec_from_response(PROTO_CMD_REC_STATUS,
                                       PROTO_ST_BUSY, st_rec, 1U, &rec),
                  "error says nothing");

    zassert_true(nt_rec_from_response(PROTO_CMD_REC_START_ALL, PROTO_ST_OK,
                                      NULL, 0U, &rec) && rec, "started");
    zassert_true(nt_rec_from_response(PROTO_CMD_REC_START,
                                      PROTO_ST_RECORDING, NULL, 0U, &rec) &&
                 rec, "already recording");
    zassert_false(nt_rec_from_response(PROTO_CMD_REC_START,
                                       PROTO_ST_NOT_SYNCED, NULL, 0U, &rec),
                  "refused start says nothing");
    zassert_true(nt_rec_from_response(PROTO_CMD_REC_STOP, PROTO_ST_OK,
                                      NULL, 0U, &rec) && !rec, "stopped");
    zassert_true(nt_rec_from_response(PROTO_CMD_REC_STOP,
                                      PROTO_ST_NOT_RECORDING, NULL, 0U,
                                      &rec) && !rec, "was not recording");
    zassert_false(nt_rec_from_response(PROTO_CMD_GET_TIME, PROTO_ST_OK,
                                       st_rec, 1U, &rec), "other command");
}

ZTEST(recording, test_parse_get_time)
{
    /* now_us 0x0102030405060708, sync_state 2, then 8 more bytes. */
    static const uint8_t p[18] = {
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x02,
        0, 0, 0, 0, 0, 0, 0, 0, 0xAA
    };
    int64_t now = 0;
    uint8_t ss  = 0U;

    zassert_true(nt_parse_get_time(p, 17U, &now, &ss), "17 B");
    zassert_equal(now, 0x0102030405060708LL, "now_us");
    zassert_equal(ss, 2U, "sync_state");
    zassert_true(nt_parse_get_time(p, 18U, &now, &ss), "longer accepted");
    zassert_false(nt_parse_get_time(p, 16U, &now, &ss), "short");
}
