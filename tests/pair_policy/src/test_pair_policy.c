/**
 * @file    test_pair_policy.c
 * @brief   Bonding policy (pair_policy.c), checked against SISMO_node
 *          docs/security.md section 5.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "pair_policy.h"

static const uint8_t s_a1[6] = { 1, 2, 3, 4, 5, 6 };
static const uint8_t s_a2[6] = { 9, 9, 9, 9, 9, 9 };

/* ---- What a link end means --------------------------------------------- */

ZTEST_SUITE(pp_link_end, NULL, NULL, NULL, NULL, NULL);

ZTEST(pp_link_end, test_secured_is_an_ordinary_loss)
{
    uint8_t pe = 0xAAU;

    zassert_equal(pp_on_link_end(true, 0U, 0x08U, &pe), PP_ACT_NONE, "");
    zassert_equal(pe, PP_ERR_NONE, "");
    /* Secured once, then refused later on the same link: still a loss. */
    zassert_equal(pp_on_link_end(true, 6U, 0x13U, &pe), PP_ACT_NONE, "");
}

ZTEST(pp_link_end, test_key_missing_pairs_again)
{
    uint8_t pe = 0U;

    zassert_equal(pp_on_link_end(false, PP_ERR_KEY_MISSING, 0x06U, &pe),
                  PP_ACT_REPAIR, "");
    zassert_equal(pe, PP_ERR_KEY_MISSING, "");
}

ZTEST(pp_link_end, test_refused_backs_off)
{
    uint8_t pe = 0U;

    /* BT_SECURITY_ERR_PAIR_NOT_ALLOWED: the node's window is closed. */
    zassert_equal(pp_on_link_end(false, 6U, 0x13U, &pe), PP_ACT_BACKOFF, "");
    zassert_equal(pe, 6U, "");
}

ZTEST(pp_link_end, test_never_established_backs_off)
{
    uint8_t pe = 0U;

    zassert_equal(pp_on_link_end(false, 0U, PP_HCI_CONN_FAIL, &pe),
                  PP_ACT_BACKOFF, "");
    zassert_equal(pe, PP_ERR_NO_CONN, "");
    /* Seen on the bench: pairing fails "unspecified" (9) first. */
    zassert_equal(pp_on_link_end(false, 9U, PP_HCI_CONN_FAIL, &pe),
                  PP_ACT_BACKOFF, "");
    zassert_equal(pe, PP_ERR_NO_CONN, "the reason wins");
}

ZTEST(pp_link_end, test_lost_in_setup_retries)
{
    uint8_t pe = 0xAAU;

    /* Supervision timeout before security finished (node reset). */
    zassert_equal(pp_on_link_end(false, 0U, 0x08U, &pe), PP_ACT_NONE, "");
    zassert_equal(pe, PP_ERR_NONE, "");
    zassert_equal(pp_on_link_end(false, 0U, 0x08U, NULL), PP_ACT_NONE, "");
}

/* ---- Back-off ---------------------------------------------------------- */

ZTEST_SUITE(pp_backoff, NULL, NULL, NULL, NULL, NULL);

ZTEST(pp_backoff, test_blocked_for_60_s)
{
    pp_backoff_t b;

    pp_backoff_init(&b);
    zassert_false(pp_blocked(&b, s_a1, 1U, 1000U), "nothing yet");
    pp_refuse(&b, 3U, s_a1, 1U, 6U, 1000U);
    zassert_true(pp_blocked(&b, s_a1, 1U, 1000U), "");
    zassert_true(pp_blocked(&b, s_a1, 1U, 1000U + PP_BACKOFF_MS - 1U), "");
    zassert_false(pp_blocked(&b, s_a1, 0U, 2000U), "other type");
    zassert_false(pp_blocked(&b, s_a2, 1U, 2000U), "other address");
    zassert_false(pp_blocked(&b, s_a1, 1U, 1000U + PP_BACKOFF_MS), "ended");
    zassert_false(b.e[0].used, "entry dropped");
}

ZTEST(pp_backoff, test_uptime_wrap)
{
    pp_backoff_t b;

    pp_backoff_init(&b);
    pp_refuse(&b, 3U, s_a1, 1U, 6U, 0xFFFFF000U);
    zassert_true(pp_blocked(&b, s_a1, 1U, 0x00001000U), "8 s later");
    zassert_false(pp_blocked(&b, s_a1, 1U, 0xFFFFF000U + PP_BACKOFF_MS), "");
}

ZTEST(pp_backoff, test_refuse_again_restarts)
{
    pp_backoff_t b;
    pp_refused_t out[PP_REFUSED_MAX];

    pp_backoff_init(&b);
    pp_refuse(&b, 3U, s_a1, 1U, 6U, 0U);
    pp_refuse(&b, 3U, s_a1, 1U, PP_ERR_NO_CONN, 50000U);
    zassert_equal(pp_refused_list(&b, 50000U, out, PP_REFUSED_MAX), 1U,
                  "one entry");
    zassert_equal(out[0].pair_error, PP_ERR_NO_CONN, "latest error");
    zassert_true(pp_blocked(&b, s_a1, 1U, 100000U), "restarted at 50 s");
}

ZTEST(pp_backoff, test_clear)
{
    pp_backoff_t b;

    pp_backoff_init(&b);
    pp_refuse(&b, 3U, s_a1, 1U, 6U, 0U);
    pp_refuse(&b, 4U, s_a2, 1U, 6U, 0U);
    pp_clear(&b, s_a1, 1U);
    zassert_false(pp_blocked(&b, s_a1, 1U, 1U), "cleared");
    zassert_true(pp_blocked(&b, s_a2, 1U, 1U), "kept");
    pp_clear(&b, NULL, 0U);
    zassert_false(pp_blocked(&b, s_a2, 1U, 1U), "all cleared");
}

ZTEST(pp_backoff, test_full_replaces_oldest)
{
    pp_backoff_t b;
    pp_refused_t out[PP_REFUSED_MAX];
    uint8_t      a[6] = { 0 };
    uint32_t     i;
    size_t       n;

    pp_backoff_init(&b);
    for (i = 0U; i < PP_REFUSED_MAX; i++)
    {
        a[0] = (uint8_t)(i + 1U);
        pp_refuse(&b, (uint8_t)(i + 1U), a, 1U, 6U, i * 1000U);
    }
    pp_refuse(&b, 9U, s_a2, 1U, 6U, 10000U);
    n = pp_refused_list(&b, 10000U, out, PP_REFUSED_MAX);
    zassert_equal(n, PP_REFUSED_MAX, "still full");
    a[0] = 1U;
    zassert_false(pp_blocked(&b, a, 1U, 10000U), "oldest replaced");
    zassert_true(pp_blocked(&b, s_a2, 1U, 10000U), "new one kept");
}

ZTEST(pp_backoff, test_list_drops_ended)
{
    pp_backoff_t b;
    pp_refused_t out[PP_REFUSED_MAX];

    pp_backoff_init(&b);
    pp_refuse(&b, 3U, s_a1, 1U, 6U, 0U);
    pp_refuse(&b, 4U, s_a2, 0U, PP_ERR_NO_CONN, 30000U);
    zassert_equal(pp_refused_list(&b, PP_BACKOFF_MS, out, PP_REFUSED_MAX),
                  1U, "first ended");
    zassert_equal(out[0].node_id, 4U, "");
    zassert_equal(out[0].addr_type, 0U, "");
    zassert_mem_equal(out[0].addr, s_a2, 6U, "");
    zassert_equal(pp_refused_list(&b, 0U, out, 0U), 0U, "cap 0");
}

/* ---- node_id last seen ------------------------------------------------- */

ZTEST_SUITE(pp_seen, NULL, NULL, NULL, NULL, NULL);

ZTEST(pp_seen, test_note_and_find)
{
    pp_seen_t s;

    pp_seen_init(&s);
    zassert_equal(pp_seen_id(&s, s_a1, 1U), 0U, "unknown");
    zassert_true(pp_seen_note(&s, s_a1, 1U, 3U), "new");
    zassert_false(pp_seen_note(&s, s_a1, 1U, 3U), "same, no change");
    zassert_equal(pp_seen_id(&s, s_a1, 1U), 3U, "");
    zassert_equal(pp_seen_id(&s, s_a1, 0U), 0U, "other type");
    zassert_true(pp_seen_note(&s, s_a1, 1U, 5U), "node ID changed");
    zassert_equal(pp_seen_id(&s, s_a1, 1U), 5U, "");
}

ZTEST(pp_seen, test_forget)
{
    pp_seen_t s;

    pp_seen_init(&s);
    (void)pp_seen_note(&s, s_a1, 1U, 3U);
    (void)pp_seen_note(&s, s_a2, 1U, 4U);
    zassert_true(pp_seen_forget(&s, s_a1, 1U), "");
    zassert_false(pp_seen_forget(&s, s_a1, 1U), "already gone");
    zassert_equal(pp_seen_id(&s, s_a2, 1U), 4U, "kept");
    zassert_true(pp_seen_forget(&s, NULL, 0U), "all");
    zassert_equal(pp_seen_id(&s, s_a2, 1U), 0U, "");
}

ZTEST(pp_seen, test_full_replaces_in_turn)
{
    pp_seen_t s;
    uint8_t   a[6] = { 0 };
    uint32_t  i;

    pp_seen_init(&s);
    for (i = 0U; i <= PP_SEEN_MAX; i++)
    {
        a[0] = (uint8_t)(i + 1U);
        (void)pp_seen_note(&s, a, 1U, (uint8_t)(i + 1U));
    }
    a[0] = 1U;
    zassert_equal(pp_seen_id(&s, a, 1U), 0U, "first replaced");
    a[0] = (uint8_t)(PP_SEEN_MAX + 1U);
    zassert_equal(pp_seen_id(&s, a, 1U), PP_SEEN_MAX + 1U, "newest kept");
}

ZTEST(pp_seen, test_store_load)
{
    pp_seen_t s;
    pp_seen_t r;
    uint8_t   buf[PP_SEEN_STORE_MAX];
    size_t    n;

    pp_seen_init(&s);
    (void)pp_seen_note(&s, s_a1, 1U, 3U);
    (void)pp_seen_note(&s, s_a2, 0U, 4U);
    n = pp_seen_store(&s, buf, sizeof(buf));
    zassert_equal(n, 1U + (2U * PP_SEEN_ENTRY_LEN), "");
    zassert_equal(buf[0], 2U, "count");
    zassert_equal(pp_seen_load(&r, buf, n), 0, "");
    zassert_equal(pp_seen_id(&r, s_a1, 1U), 3U, "");
    zassert_equal(pp_seen_id(&r, s_a2, 0U), 4U, "");
    zassert_equal(pp_seen_store(&s, buf, sizeof(buf) - 1U), 0U, "cap");
    zassert_equal(pp_seen_load(&r, buf, n - 1U), -EINVAL, "short");
    zassert_equal(pp_seen_id(&r, s_a1, 1U), 0U, "left empty");
    buf[0] = (uint8_t)(PP_SEEN_MAX + 1U);
    zassert_equal(pp_seen_load(&r, buf, 1U + ((PP_SEEN_MAX + 1U) *
                                             PP_SEEN_ENTRY_LEN)),
                  -EINVAL, "too many");
}
