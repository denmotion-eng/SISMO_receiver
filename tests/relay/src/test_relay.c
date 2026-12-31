/**
 * @file    test_relay.c
 * @brief   Relay protocol logic (relay_core.c), checked against
 *          docs/relay_protocol.md: envelope bytes of section 9, the refusal
 *          rules of sections 3 and 4.3, the in-flight table (4.1), the
 *          download tracker (4.4) and the receiver payloads (5).
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "proto_defs.h"
#include "proto_frame.h"
#include "relay_core.h"
#include "sismo_le.h"

/* Build an envelope addr + request frame into env. */
static size_t prv_env(uint8_t *env, size_t cap, uint8_t addr, uint8_t id,
                      uint8_t seq, const uint8_t *payload, uint16_t plen)
{
    size_t len = 0U;

    env[0] = addr;
    zassert_equal(proto_frame_build_request(&env[1], cap - 1U, id, seq,
                                            payload, plen, &len),
                  PROTO_FRAME_OK, "build");
    return len + 1U;
}

/* ---- Envelope ---------------------------------------------------------- */

ZTEST_SUITE(envelope, NULL, NULL, NULL, NULL, NULL);

ZTEST(envelope, test_parse_example)
{
    /* Section 9: GET_VERSION to node 3, seq 5. */
    static const uint8_t env[] = { 0x03, 0x06, 0x00, 0x10, 0x05, 0x8f,
                                   0xf0 };
    relay_env_t e;

    zassert_equal(relay_env_parse(env, sizeof(env), &e), 0, "parse");
    zassert_equal(e.addr, 3U, "addr");
    zassert_equal(e.id, PROTO_CMD_GET_VERSION, "id");
    zassert_equal(e.seq, 5U, "seq");
    zassert_equal(e.frame_len, 6U, "frame_len");
    zassert_equal_ptr(e.frame, &env[1], "frame pointer");
    zassert_equal(e.payload_len, 0U, "payload");
}

ZTEST(envelope, test_parse_rejects)
{
    uint8_t     env[16];
    relay_env_t e;
    size_t      n = prv_env(env, sizeof(env), 3U, PROTO_CMD_GET_VERSION, 5U,
                            NULL, 0U);

    /* A lost byte changes the length: no longer matches len. */
    zassert_equal(relay_env_parse(env, n - 1U, &e), -EINVAL, "short");
    /* An extra byte after the frame. */
    env[n] = 0x55U;
    zassert_equal(relay_env_parse(env, n + 1U, &e), -EINVAL, "long");
    /* Bad CRC. */
    env[n - 1U] ^= 0x01U;
    zassert_equal(relay_env_parse(env, n, &e), -EINVAL, "crc");
    /* Address alone. */
    zassert_equal(relay_env_parse(env, 1U, &e), -EINVAL, "addr only");
    zassert_equal(relay_env_parse(NULL, n, &e), -EINVAL, "NULL");
}

ZTEST(envelope, test_no_node_example)
{
    /* Section 9: REC_STATUS seq 1 to node 7, not connected: NO_NODE. */
    static const uint8_t env_expect[]  = { 0x07, 0x07, 0x00, 0x23, 0x01,
                                           0x20, 0x1d, 0xbe };
    static const uint8_t wire_expect[] = { 0x00, 0x03, 0x07, 0x07, 0x06,
                                           0x23, 0x01, 0x20, 0x1d, 0xbe,
                                           0x00 };
    uint8_t env[16];
    uint8_t wire[RELAY_WIRE_LEN(16U)];
    size_t  elen = 0U;
    size_t  wlen = 0U;

    zassert_equal(relay_env_response(7U, PROTO_CMD_REC_STATUS, 1U,
                                     RELAY_ST_NO_NODE, NULL, 0U, env,
                                     sizeof(env), &elen), 0, "response");
    zassert_equal(elen, sizeof(env_expect), "env length");
    zassert_mem_equal(env, env_expect, sizeof(env_expect), "env bytes");
    zassert_equal(relay_env_encode(env, elen, wire, sizeof(wire), &wlen), 0,
                  "encode");
    zassert_equal(wlen, sizeof(wire_expect), "wire length");
    zassert_mem_equal(wire, wire_expect, sizeof(wire_expect), "wire bytes");
}

ZTEST(envelope, test_encode_largest_node_frame)
{
    /* A 495-byte node event, with zeros in it, round-trips through COBS. */
    static uint8_t env[496];
    static uint8_t wire[RELAY_WIRE_LEN(496U)];
    static uint8_t back[496];
    size_t         wlen = 0U;
    size_t         blen = 0U;
    size_t         i;

    for (i = 0U; i < sizeof(env); i++)
    {
        env[i] = (uint8_t)(i % 7U);
    }
    zassert_equal(relay_env_encode(env, sizeof(env), wire, sizeof(wire),
                                   &wlen), 0, "encode");
    zassert_equal(wire[0], 0x00U, "leading delimiter");
    zassert_equal(wire[wlen - 1U], 0x00U, "trailing delimiter");
    for (i = 1U; i < (wlen - 1U); i++)
    {
        zassert_not_equal(wire[i], 0x00U, "zero inside at %u",
                          (unsigned int)i);
    }
    zassert_equal(proto_cobs_decode(&wire[1], wlen - 2U, back, sizeof(back),
                                    &blen), PROTO_FRAME_OK, "decode");
    zassert_equal(blen, sizeof(env), "length back");
    zassert_mem_equal(back, env, sizeof(env), "bytes back");
    /* One byte short of room. */
    zassert_equal(relay_env_encode(env, sizeof(env), wire,
                                   RELAY_WIRE_LEN(496U) - 1U, &wlen),
                  -EINVAL, "too small");
}

ZTEST(envelope, test_response_with_payload)
{
    static const uint8_t pl[] = { 0xAA, 0x00, 0xBB };
    uint8_t       env[32];
    size_t        elen = 0U;
    proto_frame_t f;

    zassert_equal(relay_env_response(0U, RELAY_CMD_R_GET_STATUS, 9U, 0U, pl,
                                     sizeof(pl), env, sizeof(env), &elen),
                  0, "response");
    zassert_equal(elen, 1U + sizeof(pl) + PROTO_RSP_OVERHEAD, "length");
    zassert_equal(proto_frame_parse_response(&env[1], elen - 1U, &f),
                  PROTO_FRAME_OK, "parse back");
    zassert_equal(f.id, RELAY_CMD_R_GET_STATUS, "id");
    zassert_equal(f.seq, 9U, "seq");
    zassert_mem_equal(f.payload, pl, sizeof(pl), "payload");
    zassert_equal(relay_env_response(0U, 0x81U, 0U, 0U, pl, sizeof(pl), env,
                                     10U, &elen), -EINVAL, "too small");
}

/* ---- Routing rules ----------------------------------------------------- */

ZTEST_SUITE(rules, NULL, NULL, NULL, NULL, NULL);

static uint8_t prv_check(uint8_t addr, uint8_t id, uint16_t plen)
{
    static const uint8_t zeros[500] = { 0 };
    uint8_t     env[520];
    relay_env_t e;
    size_t      n = prv_env(env, sizeof(env), addr, id, 1U, zeros, plen);

    zassert_equal(relay_env_parse(env, n, &e), 0, "parse");
    return relay_check_node_request(&e);
}

ZTEST(rules, test_sync_beacon_refused)
{
    zassert_equal(prv_check(3U, PROTO_CMD_SYNC_BEACON, 8U),
                  RELAY_ST_REFUSED, "to one node");
    zassert_equal(prv_check(RELAY_ADDR_ALL, PROTO_CMD_SYNC_BEACON, 8U),
                  RELAY_ST_REFUSED, "to every node");
}

ZTEST(rules, test_request_size)
{
    /* 495-byte frame (SISMO_node step 10b-3): payload 489. */
    zassert_equal(prv_check(3U, PROTO_CMD_DFU_SMP, 489U), 0U, "495 B");
    zassert_equal(prv_check(3U, PROTO_CMD_DFU_SMP, 490U),
                  RELAY_ST_REFUSED, "496 B");
    zassert_equal(prv_check(3U, PROTO_CMD_SET_PREVIEW, 59U), 0U,
                  "65 B, refused before 10b-3");
    /* An update goes to one node at a time. */
    zassert_equal(prv_check(RELAY_ADDR_ALL, PROTO_CMD_DFU_SMP, 100U),
                  RELAY_ST_REFUSED, "DFU_SMP to every node");
    zassert_equal(prv_check(RELAY_ADDR_ALL, PROTO_CMD_ENTER_DFU, 0U),
                  RELAY_ST_REFUSED, "ENTER_DFU to every node");
}

ZTEST(rules, test_one_node_anything)
{
    /* To one node, everything but SYNC_BEACON passes (the node decides). */
    zassert_equal(prv_check(3U, PROTO_CMD_SESS_ERASE, 4U), 0U, "erase");
    zassert_equal(prv_check(3U, PROTO_CMD_SESS_READ, 13U), 0U, "read");
    zassert_equal(prv_check(3U, PROTO_CMD_ENTER_DFU, 0U), 0U, "dfu");
    zassert_equal(prv_check(3U, 0x7FU, 0U), 0U, "unknown id");
}

ZTEST(rules, test_every_node_refused)
{
    static const uint8_t refused[] = {
        PROTO_CMD_SESS_ERASE, PROTO_CMD_ERASE_ALL_PREPARE,
        PROTO_CMD_ERASE_ALL_CONFIRM, PROTO_CMD_ENTER_DFU,
        PROTO_CMD_SET_IDENTITY, PROTO_CMD_SESS_READ, PROTO_CMD_REC_START,
        PROTO_CMD_SESS_READ_ABORT, PROTO_CMD_REBOOT, 0x7FU
    };
    size_t i;

    for (i = 0U; i < sizeof(refused); i++)
    {
        zassert_equal(prv_check(RELAY_ADDR_ALL, refused[i], 0U),
                      RELAY_ST_REFUSED, "id 0x%02x", refused[i]);
    }
}

ZTEST(rules, test_every_node_allowed)
{
    static const uint8_t allowed[] = {
        PROTO_CMD_REC_START_ALL, PROTO_CMD_REC_STOP, PROTO_CMD_REC_STATUS,
        PROTO_CMD_GET_TIME, PROTO_CMD_SET_PREVIEW, PROTO_CMD_SET_RATE,
        PROTO_CMD_SET_RANGE, PROTO_CMD_GET_VERSION, PROTO_CMD_GET_BATTERY,
        PROTO_CMD_GET_ENVIRONMENT, PROTO_CMD_GET_RATE, PROTO_CMD_GET_RANGE,
        PROTO_CMD_GET_PREVIEW, PROTO_CMD_GET_IDENTITY, PROTO_CMD_SELF_TEST,
        PROTO_CMD_SESS_LIST
    };
    size_t i;

    for (i = 0U; i < sizeof(allowed); i++)
    {
        zassert_equal(prv_check(RELAY_ADDR_ALL, allowed[i], 0U), 0U,
                      "id 0x%02x", allowed[i]);
    }
}

/* ---- Requests in flight ------------------------------------------------ */

ZTEST_SUITE(track, NULL, NULL, NULL, NULL, NULL);

ZTEST(track, test_add_take)
{
    relay_track_t t;

    relay_track_init(&t);
    zassert_equal(relay_track_add(&t, 1U, 0x10U, 5U, 100U), 0, "add");
    zassert_true(relay_track_has(&t, 1U, 0x10U, 5U), "has");
    zassert_false(relay_track_has(&t, 2U, 0x10U, 5U), "other node");
    zassert_false(relay_track_has(&t, 1U, 0x10U, 6U), "other seq");
    zassert_false(relay_track_take(&t, 1U, 0x11U, 5U), "other id");
    zassert_true(relay_track_take(&t, 1U, 0x10U, 5U), "take");
    zassert_false(relay_track_has(&t, 1U, 0x10U, 5U), "gone");
    zassert_false(relay_track_take(&t, 1U, 0x10U, 5U), "twice");
}

ZTEST(track, test_retry_one_entry)
{
    relay_track_t t;
    uint32_t      i;

    relay_track_init(&t);
    /* A retry refreshes the entry: the table never fills with retries. */
    for (i = 0U; i < (2U * RELAY_TRACK_MAX); i++)
    {
        zassert_equal(relay_track_add(&t, 1U, 0x31U, 9U, i), 0, "retry");
    }
    zassert_true(relay_track_take(&t, 1U, 0x31U, 9U), "take");
    zassert_false(relay_track_take(&t, 1U, 0x31U, 9U), "only one");
}

ZTEST(track, test_full)
{
    relay_track_t t;
    uint32_t      i;

    relay_track_init(&t);
    for (i = 0U; i < RELAY_TRACK_MAX; i++)
    {
        zassert_equal(relay_track_add(&t, 1U, 0x10U, (uint8_t)i, 0U), 0,
                      "add %u", i);
    }
    zassert_equal(relay_track_add(&t, 1U, 0x10U, 200U, 0U), -ENOMEM,
                  "full");
}

ZTEST(track, test_expire)
{
    relay_track_t t;

    relay_track_init(&t);
    (void)relay_track_add(&t, 1U, 0x10U, 1U, 1000U);
    (void)relay_track_add(&t, 1U, 0x10U, 2U, 3000U);
    zassert_equal(relay_track_expire(&t, 5999U), 0U, "none yet");
    zassert_equal(relay_track_expire(&t, 6000U), 1U, "first");
    zassert_false(relay_track_has(&t, 1U, 0x10U, 1U), "first gone");
    zassert_true(relay_track_has(&t, 1U, 0x10U, 2U), "second kept");

    /* Across the 32-bit wrap of the ms clock. */
    relay_track_init(&t);
    (void)relay_track_add(&t, 1U, 0x10U, 3U, 0xFFFFFF00U);
    zassert_equal(relay_track_expire(&t, 0x00001000U), 0U, "wrap, early");
    zassert_equal(relay_track_expire(&t, 0x00001300U), 1U, "wrap, late");
}

ZTEST(track, test_pop_node)
{
    relay_track_t       t;
    relay_track_entry_t e;
    uint32_t            n = 0U;

    relay_track_init(&t);
    (void)relay_track_add(&t, 1U, 0x10U, 1U, 0U);
    (void)relay_track_add(&t, 2U, 0x23U, 2U, 0U);
    (void)relay_track_add(&t, 1U, 0x31U, 3U, 0U);
    while (relay_track_pop_node(&t, 1U, &e))
    {
        zassert_equal(e.node_id, 1U, "node");
        n++;
    }
    zassert_equal(n, 2U, "two for node 1");
    zassert_true(relay_track_has(&t, 2U, 0x23U, 2U), "node 2 kept");
}

/* ---- Download ---------------------------------------------------------- */

ZTEST_SUITE(download, NULL, NULL, NULL, NULL, NULL);

ZTEST(download, test_one_at_a_time)
{
    relay_dl_t dl;

    relay_dl_init(&dl);
    zassert_equal(relay_dl_check(&dl, 1U), 0U, "free");
    relay_dl_begin(&dl, 1U, 0U);
    zassert_equal(relay_dl_check(&dl, 1U), 0U, "same node may re-read");
    zassert_equal(relay_dl_check(&dl, 2U), RELAY_ST_DL_ACTIVE, "other");
    relay_dl_response(&dl, 1U, PROTO_ST_OK, 10U);
    relay_dl_chunk(&dl, 1U, 20U);
    relay_dl_end(&dl, 2U);
    zassert_equal(relay_dl_check(&dl, 2U), RELAY_ST_DL_ACTIVE,
                  "end by another node does nothing");
    relay_dl_end(&dl, 1U);
    zassert_equal(relay_dl_check(&dl, 2U), 0U, "ended");
}

ZTEST(download, test_refused_response_frees)
{
    relay_dl_t dl;

    relay_dl_init(&dl);
    relay_dl_begin(&dl, 1U, 0U);
    relay_dl_response(&dl, 1U, PROTO_ST_BUSY, 5U);
    zassert_equal(relay_dl_check(&dl, 2U), 0U, "freed");
}

ZTEST(download, test_stall)
{
    relay_dl_t dl;

    relay_dl_init(&dl);
    relay_dl_begin(&dl, 1U, 0U);
    relay_dl_chunk(&dl, 1U, 4000U);
    zassert_false(relay_dl_expire(&dl, 8999U), "chunk kept it alive");
    zassert_true(relay_dl_expire(&dl, 9000U), "5 s quiet");
    zassert_equal(relay_dl_check(&dl, 2U), 0U, "freed");
    zassert_false(relay_dl_expire(&dl, 20000U), "nothing to expire");
}

/* ---- Receiver payloads ------------------------------------------------- */

ZTEST_SUITE(payloads, NULL, NULL, NULL, NULL, NULL);

ZTEST(payloads, test_version)
{
    static const relay_version_t v = { 0U, 1U, 0U, "dev",
                                       "0123456789abcdef" };
    uint8_t out[RELAY_VERSION_PAYLOAD_LEN];

    zassert_equal(relay_pack_version(&v, out), 23U, "length");
    zassert_equal(out[1], 1U, "minor");
    zassert_equal(out[3], RELAY_PROTOCOL_VERSION, "relay protocol");
    zassert_mem_equal(&out[4], "dev\0\0\0\0\0", 8U, "extra");
    zassert_mem_equal(&out[12], "01234567", 8U, "git hash cut to 8");
    zassert_equal(out[20] | (out[21] << 8), 496, "max envelope (10b-3)");
    zassert_equal(out[22], 4U, "max nodes");
}

ZTEST(payloads, test_status)
{
    relay_status_t st;
    uint8_t        out[RELAY_STATUS_MAX + 8U];
    const uint8_t *n = &out[3];

    (void)memset(&st, 0, sizeof(st));
    st.clock_state = 0U;
    st.scanning    = 1U;
    st.count       = 1U;
    st.node[0].slot            = 0U;
    st.node[0].node_id         = 1U;
    st.node[0].link_state      = 2U;
    st.node[0].bt_addr[0]      = 0x11U;
    st.node[0].bt_addr[5]      = 0x66U;
    st.node[0].bt_addr_type    = 1U;
    st.node[0].rssi_dbm        = -40;
    st.node[0].interval_1250us = 24U;
    st.node[0].sync_state      = 2U;
    st.node[0].phy             = 0x22U;
    st.node[0].att_mtu         = 498U;
    st.node[0].events_forwarded = 0x01020304UL;
    st.node[0].events_dropped  = 7U;
    st.node[0].security        = RELAY_SEC_BONDED;
    st.dup_count = 1U;
    st.dup[0].node_id      = 1U;
    st.dup[0].bt_addr[0]   = 0xAAU;
    st.dup[0].bt_addr_type = 1U;

    st.refused_count = 1U;
    st.refused[0].node_id      = 2U;
    st.refused[0].bt_addr[0]   = 0xBBU;
    st.refused[0].bt_addr[5]   = 0xCCU;
    st.refused[0].bt_addr_type = 1U;
    st.refused[0].pair_error   = 0xFEU;

    zassert_equal(relay_pack_status(&st, out, sizeof(out)),
                  3U + 27U + 1U + 8U + 1U + 1U + 9U, "length");
    zassert_equal(out[1], 1U, "scanning");
    zassert_equal(out[2], 1U, "count");
    zassert_equal(n[1], 1U, "node_id");
    zassert_equal(n[3], 2U, "ready");
    zassert_equal(n[4], 0x11U, "addr lsb");
    zassert_equal(n[9], 0x66U, "addr msb");
    zassert_equal(n[10], 1U, "random");
    zassert_equal((int8_t)n[11], -40, "rssi");
    zassert_equal(n[12], 24U, "interval");
    zassert_equal(n[14], 0x22U, "phy");
    zassert_equal(n[15] | (n[16] << 8), 498, "mtu");
    zassert_equal(n[17], 0x04U, "forwarded lsb");
    zassert_equal(n[20], 0x01U, "forwarded msb");
    zassert_equal(n[21], 7U, "dropped");
    zassert_equal(n[25], 2U, "sync_state");
    zassert_equal(n[26], RELAY_SEC_BONDED, "security (R8)");
    zassert_equal(out[30], 1U, "dup_count");
    zassert_equal(out[31], 1U, "dup node_id");
    zassert_equal(out[32], 0xAAU, "dup addr");
    zassert_equal(out[38], 1U, "dup type");
    zassert_equal(out[39], 0U, "no last start-all");
    zassert_equal(out[40], 1U, "refused_count");
    zassert_equal(out[41], 2U, "refused node_id");
    zassert_equal(out[42], 0xBBU, "refused addr lsb");
    zassert_equal(out[47], 0xCCU, "refused addr msb");
    zassert_equal(out[48], 1U, "refused type");
    zassert_equal(out[49], 0xFEU, "pair_error");

    /* Every entry, a last start-all of 4 nodes and 4 refused: 209. */
    st.count         = 4U;
    st.dup_count     = 4U;
    st.refused_count = 4U;
    st.last_len      = (uint8_t)sizeof(st.last);
    zassert_equal(sizeof(st.last), 27U, "");
    zassert_equal(RELAY_STATUS_MAX, 209U, "");
    zassert_equal(relay_pack_status(&st, out, sizeof(out)), 209U, "max");
    zassert_equal(relay_pack_status(&st, out, 208U), 0U, "too small");
    st.refused_count = 5U;
    zassert_equal(relay_pack_status(&st, out, sizeof(out)), 0U, "5 refused");
    st.refused_count = 0U;
    st.count = 5U;
    zassert_equal(relay_pack_status(&st, out, sizeof(out)), 0U, "5 nodes");
}

ZTEST(payloads, test_node_state)
{
    uint8_t out[RELAY_NODE_STATE_LEN];

    zassert_equal(relay_pack_node_state(3U, 0U, 0U, 0x3EU, 2U, 0xFFU,
                                        RELAY_SEC_NONE, 0xFEU, out),
                  8U, "length");
    zassert_equal(out[0], 3U, "node");
    zassert_equal(out[3], 0x3EU, "reason");
    zassert_equal(out[4], 2U, "wheel");
    zassert_equal(out[5], 0xFFU, "sync_state not known");
    zassert_equal(out[6], RELAY_SEC_NONE, "security");
    zassert_equal(out[7], 0xFEU, "pair_error: no connection");
}

/* ---- R8 additions ------------------------------------------------------ */

ZTEST(payloads, test_bonds)
{
    relay_bond_t b[RELAY_BONDS_MAX + 1U];
    uint8_t      out[RELAY_BONDS_PAYLOAD_MAX];

    (void)memset(b, 0, sizeof(b));
    zassert_equal(relay_pack_bonds(NULL, 0U, out), 2U, "none");
    zassert_equal(out[0], 0U, "count");
    zassert_equal(out[1], RELAY_BONDS_MAX, "max");
    b[0].bt_addr[0]   = 0x11U;
    b[0].bt_addr[5]   = 0x66U;
    b[0].bt_addr_type = 1U;
    b[0].node_id      = 3U;
    b[1].node_id      = 0U;   /* not seen yet */
    zassert_equal(relay_pack_bonds(b, 2U, out), 18U, "two");
    zassert_equal(out[0], 2U, "count");
    zassert_equal(out[2], 0x11U, "addr lsb");
    zassert_equal(out[7], 0x66U, "addr msb");
    zassert_equal(out[8], 1U, "type");
    zassert_equal(out[9], 3U, "node_id");
    zassert_equal(out[17], 0U, "unknown node_id");
    zassert_equal(relay_pack_bonds(b, RELAY_BONDS_MAX, out),
                  RELAY_BONDS_PAYLOAD_MAX, "full");
    zassert_equal(relay_pack_bonds(b, RELAY_BONDS_MAX + 1U, out), 0U, "9");
}

ZTEST(payloads, test_parse_unpair)
{
    uint8_t pl[8] = { 1, 2, 3, 4, 5, 6, 1, 0 };
    uint8_t addr[6];
    uint8_t type = 0xAAU;

    zassert_equal(relay_parse_unpair(pl, 7U, addr, &type), 0U, "");
    zassert_mem_equal(addr, pl, 6U, "");
    zassert_equal(type, 1U, "");
    pl[6] = RELAY_UNPAIR_ALL;
    zassert_equal(relay_parse_unpair(pl, 7U, addr, &type), 0U, "all");
    zassert_equal(type, RELAY_UNPAIR_ALL, "");
    pl[6] = 2U;
    zassert_equal(relay_parse_unpair(pl, 7U, addr, &type),
                  PROTO_ST_BAD_PARAM, "type 2");
    pl[6] = 0U;
    zassert_equal(relay_parse_unpair(pl, 6U, addr, &type),
                  PROTO_ST_BAD_LENGTH, "short");
    zassert_equal(relay_parse_unpair(pl, 8U, addr, &type),
                  PROTO_ST_BAD_LENGTH, "long");
}

/* ---- R5 additions ------------------------------------------------------ */

ZTEST_SUITE(receiver_cmds, NULL, NULL, NULL, NULL, NULL);

ZTEST(receiver_cmds, test_scan_result)
{
    static const uint8_t addr[6] = { 1, 2, 3, 4, 5, 6 };
    static const char    name[]  = "SISMO-12345678901234";   /* 20 chars */
    uint8_t out[RELAY_SCAN_RESULT_LEN];

    zassert_equal(relay_pack_scan_result(addr, 1U, -50, 1U,
                                         RELAY_SCAN_F_LISTED,
                                         (const uint8_t *)name,
                                         strlen(name), out), 26U, "len");
    zassert_mem_equal(out, addr, 6U, "addr");
    zassert_equal(out[6], 1U, "type");
    zassert_equal((int8_t)out[7], -50, "rssi");
    zassert_equal(out[8], 1U, "node");
    zassert_equal(out[9], RELAY_SCAN_F_LISTED, "flags");
    zassert_mem_equal(&out[10], name, 16U, "name cut to 16");
    zassert_equal(relay_pack_scan_result(addr, 1U, -50, 0U, 0U,
                                         (const uint8_t *)"SISMO", 5U, out),
                  26U, "short name");
    zassert_equal(out[15], 0U, "zero-padded");
}

ZTEST(receiver_cmds, test_parse_set_nodes)
{
    static const uint8_t ok[]    = { 2, 1, 3 };
    static const uint8_t empty[] = { 0 };
    static const uint8_t short_[] = { 2, 1 };
    static const uint8_t nine[]  = { 9, 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    const uint8_t *ids = NULL;
    uint8_t        n   = 0U;

    zassert_equal(relay_parse_set_nodes(ok, 3U, &ids, &n), 0U, "ok");
    zassert_equal(n, 2U, "count");
    zassert_equal(ids[1], 3U, "ids");
    zassert_equal(relay_parse_set_nodes(empty, 1U, &ids, &n), 0U, "empty");
    zassert_equal(n, 0U, "none");
    zassert_equal(relay_parse_set_nodes(short_, 2U, &ids, &n),
                  PROTO_ST_BAD_LENGTH, "short");
    zassert_equal(relay_parse_set_nodes(nine, 10U, &ids, &n),
                  PROTO_ST_BAD_LENGTH, "9 > 8");
    zassert_equal(relay_parse_set_nodes(empty, 0U, &ids, &n),
                  PROTO_ST_BAD_LENGTH, "nothing");
}

ZTEST(receiver_cmds, test_parse_scan)
{
    static const uint8_t p[] = { 0x2C, 0x01 };
    uint16_t s = 0U;

    zassert_equal(relay_parse_scan(p, 2U, &s), 0U, "ok");
    zassert_equal(s, 300U, "300 s");
    zassert_equal(relay_parse_scan(p, 1U, &s), PROTO_ST_BAD_LENGTH, "1 B");
}

ZTEST(receiver_cmds, test_dedup)
{
    relay_dedup_t d  = { 0 };
    uint8_t       st = 0xAAU;

    zassert_false(relay_dedup_check(&d, 0x84U, 1U, 0U, &st), "empty");
    relay_dedup_store(&d, 0x84U, 1U, 0x03U, 1000U);
    zassert_true(relay_dedup_check(&d, 0x84U, 1U, 5999U, &st), "repeat");
    zassert_equal(st, 0x03U, "stored status");
    zassert_false(relay_dedup_check(&d, 0x84U, 1U, 6000U, &st), "5 s on");
    zassert_false(relay_dedup_check(&d, 0x84U, 2U, 2000U, &st), "new seq");
    zassert_false(relay_dedup_check(&d, 0x82U, 1U, 2000U, &st), "new id");
}

/* ---- Clock commands and arrival stamps (step R6) ----------------------- */

ZTEST_SUITE(clock_cmds, NULL, NULL, NULL, NULL, NULL);

ZTEST(clock_cmds, test_parse_set_time)
{
    /* utc_us 0x0102030405060708, mode 1, fix 3, 9 SV, flags 0x1F,
     * tAcc 0x000001F4 (500 ns). */
    static const uint8_t p[16] = {
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
        0x01, 0x03, 0x09, 0x1F, 0xF4, 0x01, 0x00, 0x00
    };
    relay_set_time_t r = { 0 };

    zassert_equal(relay_parse_set_time(p, 16U, &r), 0U, "ok");
    zassert_equal(r.utc_us, 0x0102030405060708LL, "utc_us");
    zassert_equal(r.mode, 1U, "mode");
    zassert_equal(r.q.fix_type, 3U, "fix");
    zassert_equal(r.q.num_sv, 9U, "sv");
    zassert_equal(r.q.gps_flags, 0x1FU, "flags");
    zassert_equal(r.q.t_acc_ns, 500U, "tAcc");
    zassert_equal(relay_parse_set_time(p, 15U, &r), PROTO_ST_BAD_LENGTH,
                  "15 B");
    zassert_equal(relay_parse_set_time(p, 9U, &r), PROTO_ST_BAD_LENGTH,
                  "old 9-byte request");
}

ZTEST(clock_cmds, test_pack_set_time)
{
    static const uint8_t want[6] = { 0x18, 0xFC, 0xFF, 0xFF, 0x01, 0x02 };
    rc_set_rsp_t r = { -1000, 1U, 2U };
    uint8_t      out[6];

    zassert_equal(relay_pack_set_time(&r, out), 6U, "len");
    zassert_mem_equal(out, want, 6U, "payload");
}

ZTEST(clock_cmds, test_pack_get_time)
{
    rc_info_t i = {
        .now_us = 1767225600000000LL, .clock_state = 2U, .time_source = 1U,
        .hold_flags = 0x05U, .ms_since_gps = 0xFFFFFFFFU,
        .last_offset_us = -2, .max_offset_us = 300, .rate_ppb = -20000,
        .gps_quality = 2U, .gps_good_run = 255U
    };
    uint8_t out[29];

    zassert_equal(relay_pack_get_time(&i, out), 29U, "len");
    zassert_equal(le_get_i64(&out[0]), 1767225600000000LL, "now");
    zassert_equal(out[8], 2U, "state");
    zassert_equal(out[9], 1U, "source");
    zassert_equal(out[10], 0x05U, "hold");
    zassert_equal(le_get_u32(&out[11]), 0xFFFFFFFFU, "ms since gps");
    zassert_equal(le_get_i32(&out[15]), -2, "last");
    zassert_equal(le_get_i32(&out[19]), 300, "max");
    zassert_equal(le_get_i32(&out[23]), -20000, "rate");
    zassert_equal(out[27], 2U, "quality");
    zassert_equal(out[28], 255U, "good run");
}

ZTEST(clock_cmds, test_stamp_order)
{
    /* Two frames 00 a b 00 | 00 c 00 in three USB chunks. */
    static const uint8_t c1[] = { 0x00, 0x11, 0x22 };
    static const uint8_t c2[] = { 0x00, 0x00, 0x33 };
    static const uint8_t c3[] = { 0x00 };
    relay_stamp_t s;
    int64_t       t = 0;

    relay_stamp_init(&s);
    zassert_false(relay_stamp_take(&s, &t), "nothing yet");
    relay_stamp_put(&s, c1, sizeof(c1), 100);
    relay_stamp_put(&s, c2, sizeof(c2), 200);
    relay_stamp_put(&s, c3, sizeof(c3), 300);
    zassert_true(relay_stamp_take(&s, &t) && (t == 100), "1st 00");
    zassert_true(relay_stamp_take(&s, &t) && (t == 200), "end of frame 1");
    zassert_true(relay_stamp_take(&s, &t) && (t == 200), "start of 2");
    zassert_true(relay_stamp_take(&s, &t) && (t == 300), "end of frame 2");
    zassert_false(relay_stamp_take(&s, &t), "all taken");
}

ZTEST(clock_cmds, test_stamp_overrun)
{
    static const uint8_t z = 0x00;
    relay_stamp_t s;
    int64_t       t = 0;
    uint32_t      k;

    relay_stamp_init(&s);
    /* RELAY_STAMP_N + 2 delimiters before the thread reads any: the first
     * two stamps are lost, the rest come in order. */
    for (k = 0U; k < (RELAY_STAMP_N + 2U); k++)
    {
        relay_stamp_put(&s, &z, 1U, (int64_t)k);
    }
    zassert_false(relay_stamp_take(&s, &t), "lost 0");
    zassert_false(relay_stamp_take(&s, &t), "lost 1");
    for (k = 2U; k < (RELAY_STAMP_N + 2U); k++)
    {
        zassert_true(relay_stamp_take(&s, &t), "kept %u", k);
        zassert_equal(t, (int64_t)k, "stamp %u", k);
    }
    zassert_false(relay_stamp_take(&s, &t), "all taken");
}

ZTEST(clock_cmds, test_dedup_payload)
{
    static const uint8_t pl[6] = { 1, 2, 3, 4, 5, 6 };
    relay_dedup_t  d  = { 0 };
    uint8_t        st = 0U;
    uint16_t       n  = 99U;
    const uint8_t *p;

    relay_dedup_store(&d, 0x85U, 7U, 0x00U, 0U);
    relay_dedup_store_payload(&d, pl, 6U);
    zassert_true(relay_dedup_check(&d, 0x85U, 7U, 10U, &st), "repeat");
    p = relay_dedup_payload(&d, &n);
    zassert_equal(n, 6U, "len");
    zassert_mem_equal(p, pl, 6U, "payload");
    relay_dedup_store(&d, 0x84U, 8U, 0x00U, 20U);
    (void)relay_dedup_payload(&d, &n);
    zassert_equal(n, 0U, "a later command keeps no payload");
}

/* ---- REC_START_ALL to every node (section 4.3, RP-14, step R7) --------- */

ZTEST_SUITE(start_all, NULL, NULL, NULL, NULL, NULL);

ZTEST(start_all, test_parse)
{
    uint8_t p[29] = { 0 };
    uint8_t flags = 0xAAU;
    int64_t at    = 0;

    p[20] = PROTO_START_ALLOW_UNSYNCED;
    le_put_i64(&p[21], 1700000000123456LL);
    zassert_true(relay_start_all_parse(p, 29U, &flags, &at), "new form");
    zassert_equal(flags, PROTO_START_ALLOW_UNSYNCED, "");
    zassert_equal(at, 1700000000123456LL, "");

    le_put_i64(&p[20], 42LL);
    zassert_true(relay_start_all_parse(p, 28U, &flags, &at), "old form");
    zassert_equal(flags, 0U, "old form: flags 0");
    zassert_equal(at, 42LL, "");

    zassert_false(relay_start_all_parse(p, 27U, &flags, &at), "");
    zassert_false(relay_start_all_parse(p, 30U, &flags, &at), "");
    zassert_false(relay_start_all_parse(NULL, 29U, &flags, &at), "");
}

ZTEST(start_all, test_margin)
{
    const int64_t now = 1700000000000000LL;

    zassert_false(relay_start_too_soon(0, now), "start now");
    zassert_false(relay_start_too_soon(now + RELAY_START_MARGIN_US, now),
                  "200 ms ahead");
    zassert_true(relay_start_too_soon(now + RELAY_START_MARGIN_US - 1, now),
                 "just under");
    zassert_true(relay_start_too_soon(now - 1000000LL, now), "past");
}

ZTEST(start_all, test_late_after_check)
{
    const int64_t now = 1700000000000000LL;

    zassert_false(relay_start_too_late(0, now), "start now");
    zassert_false(relay_start_too_late(now + RELAY_START_LATE_US, now), "");
    zassert_true(relay_start_too_late(now + RELAY_START_LATE_US - 1, now),
                 "");
    zassert_true(relay_start_too_late(now - 5000LL, now), "passed");
}

static relay_sc_node_t prv_n(uint8_t id, uint8_t ss, uint8_t ver,
                             uint32_t answers)
{
    relay_sc_node_t n;

    n.node_id      = id;
    n.sync_state   = ss;
    n.proto_ver    = ver;
    n.time_answers = answers;
    return n;
}

/* Every node fresh and locked: GO, only once all answered. */
ZTEST(start_all, test_all_locked_go)
{
    relay_sc_node_t v[3];
    relay_sc_t      sc;

    v[0] = prv_n(1U, PROTO_SYNC_LOCKED, 2U, 10U);
    v[1] = prv_n(2U, PROTO_SYNC_LOCKED, 2U, 7U);
    v[2] = prv_n(3U, PROTO_SYNC_LOCKED, 2U, 0U);
    relay_sc_begin(&sc, v, 3U, 1000U);
    zassert_true(sc.active, "");
    zassert_equal(sc.n, 3U, "");
    zassert_equal(relay_sc_step(&sc, v, 3U, 1000U), RELAY_SC_WAIT,
                  "polled state is not fresh");
    v[0].time_answers++;
    v[2].time_answers++;
    zassert_equal(relay_sc_step(&sc, v, 3U, 1040U), RELAY_SC_WAIT, "one left");
    v[1].time_answers++;
    zassert_equal(relay_sc_step(&sc, v, 3U, 1060U), RELAY_SC_GO, "");
    zassert_false(sc.active, "done");
    zassert_equal(relay_sc_step(&sc, v, 3U, 1070U), RELAY_SC_REFUSE,
                  "not active");
}

/* A fresh answer not locked refuses at once, even if locked before. */
ZTEST(start_all, test_one_not_locked_refuses)
{
    relay_sc_node_t v[2];
    relay_sc_t      sc;

    v[0] = prv_n(1U, PROTO_SYNC_LOCKED, 2U, 5U);
    v[1] = prv_n(2U, PROTO_SYNC_LOCKED, 2U, 5U);
    relay_sc_begin(&sc, v, 2U, 0U);
    v[1].time_answers++;
    v[1].sync_state = PROTO_SYNC_ACQUIRING;
    zassert_equal(relay_sc_step(&sc, v, 2U, 30U), RELAY_SC_REFUSE,
                  "node 2 lost its lock");
    zassert_false(sc.active, "");
}

/* No fresh answer within RELAY_SC_WAIT_MS: refused. */
ZTEST(start_all, test_timeout_refuses)
{
    relay_sc_node_t v[2];
    relay_sc_t      sc;

    v[0] = prv_n(1U, PROTO_SYNC_LOCKED, 2U, 5U);
    v[1] = prv_n(2U, PROTO_SYNC_LOCKED, 2U, 5U);
    relay_sc_begin(&sc, v, 2U, 0xFFFFFF00U);   /* across the wrap */
    v[0].time_answers++;
    zassert_equal(relay_sc_step(&sc, v, 2U,
                                0xFFFFFF00U + RELAY_SC_WAIT_MS - 1U),
                  RELAY_SC_WAIT, "");
    zassert_equal(relay_sc_step(&sc, v, 2U, 0xFFFFFF00U + RELAY_SC_WAIT_MS),
                  RELAY_SC_REFUSE, "node 2 never answered");
}

/* A node that leaves during the check is not waited for (RP-14: a missing
 * node does not block); a node of protocol 1 is not checked; protocol 0
 * (version not read) is. */
ZTEST(start_all, test_gone_and_old_nodes)
{
    relay_sc_node_t v[3];
    relay_sc_t      sc;

    v[0] = prv_n(1U, PROTO_SYNC_LOCKED, 2U, 5U);
    v[1] = prv_n(2U, 0xFFU, 1U, 0U);
    v[2] = prv_n(3U, PROTO_SYNC_LOCKED, 0U, 3U);
    relay_sc_begin(&sc, v, 3U, 0U);
    zassert_equal(sc.n, 2U, "protocol 1 node not checked");
    v[0].time_answers++;
    zassert_equal(relay_sc_step(&sc, v, 3U, 20U), RELAY_SC_WAIT,
                  "node 3, version unknown, still checked");
    /* node 3 left: only nodes 1 and 2 are ready now */
    zassert_equal(relay_sc_step(&sc, v, 2U, 40U), RELAY_SC_GO,
                  "node 3 gone, node 1 fresh and locked, node 2 unchecked");
}

/* ---- R_START_RESULT (section 5.1, step R7) ----------------------------- */

ZTEST_SUITE(start_result, NULL, NULL, NULL, NULL, NULL);

static const uint8_t g_ids3[] = { 1U, 2U, 3U };

ZTEST(start_result, test_all_started)
{
    relay_sr_t sr;
    uint8_t    out[RELAY_START_RESULT_MAX];

    relay_sr_begin(&sr, 9U, 31U, 1700000002000000LL, g_ids3, 3U, 100U);
    zassert_false(relay_sr_complete(&sr, 100U), "");
    zassert_false(relay_sr_note(&sr, 1U, 8U, 0U), "other seq");
    zassert_true(relay_sr_note(&sr, 1U, 9U, 0U), "");
    zassert_true(relay_sr_note(&sr, 3U, 9U, 0U), "");
    zassert_false(relay_sr_complete(&sr, 200U), "node 2 missing");
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_INCOMPLETE, "");
    zassert_true(relay_sr_note(&sr, 2U, 9U, 0U), "");
    zassert_true(relay_sr_complete(&sr, 210U), "");
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_ALL, "");

    zassert_equal(relay_pack_start_result(&sr, out), 21U, "15 + 2 x 3");
    zassert_equal(out[0], 9U, "seq");
    zassert_equal(le_get_u32(&out[1]), 31U, "session");
    zassert_equal(le_get_i64(&out[5]), 1700000002000000LL, "start_at");
    zassert_equal(out[13], RELAY_SR_ALL, "outcome");
    zassert_equal(out[14], 3U, "count");
    zassert_equal(out[15], 1U, "");
    zassert_equal(out[16], 0U, "");
    zassert_equal(out[19], 3U, "");
}

/* Some started, some refused: SPLIT, the case the web page must show. A
 * second answer for a node does not overwrite the first. */
ZTEST(start_result, test_split)
{
    relay_sr_t sr;

    relay_sr_begin(&sr, 1U, 5U, 0, g_ids3, 3U, 0U);
    (void)relay_sr_note(&sr, 1U, 1U, 0U);
    (void)relay_sr_note(&sr, 2U, 1U, PROTO_ST_BAD_PARAM);
    (void)relay_sr_note(&sr, 2U, 1U, 0U);
    (void)relay_sr_note(&sr, 3U, 1U, RELAY_ST_NODE_LOST);
    zassert_true(relay_sr_complete(&sr, 50U), "");
    zassert_equal(sr.status[1], PROTO_ST_BAD_PARAM, "first answer kept");
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_SPLIT, "");
}

ZTEST(start_result, test_none_and_timeout)
{
    relay_sr_t sr;
    uint8_t    out[RELAY_START_RESULT_MAX];

    relay_sr_begin(&sr, 2U, 5U, 0, g_ids3, 2U, 0xFFFFF000U);
    (void)relay_sr_note(&sr, 1U, 2U, RELAY_ST_NOT_ALL_SYNCED);
    (void)relay_sr_note(&sr, 2U, 2U, RELAY_ST_NOT_ALL_SYNCED);
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_NONE, "");

    relay_sr_begin(&sr, 2U, 5U, 0, g_ids3, 2U, 0xFFFFF000U);
    (void)relay_sr_note(&sr, 1U, 2U, 0U);
    zassert_false(relay_sr_complete(&sr, 0xFFFFF000U + RELAY_SR_WAIT_MS - 1U),
                  "");
    zassert_true(relay_sr_complete(&sr, 0xFFFFF000U + RELAY_SR_WAIT_MS),
                 "2 s, across the wrap");
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_INCOMPLETE,
                  "node 2 may or may not have started");
    zassert_equal(relay_pack_start_result(&sr, out), 19U, "");
    zassert_equal(out[18], RELAY_SR_NO_ANSWER, "node 2 status");

    /* No node ready: complete at once, NONE, no entries. */
    relay_sr_begin(&sr, 3U, 5U, 0, NULL, 0U, 0U);
    zassert_true(relay_sr_complete(&sr, 0U), "");
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_NONE, "");
    zassert_equal(relay_pack_start_result(&sr, out), 15U, "");
}

/* A node that answers without being in the list (it became ready during
 * the check) is added. */
ZTEST(start_result, test_late_node_added)
{
    relay_sr_t sr;

    relay_sr_begin(&sr, 4U, 5U, 0, g_ids3, 1U, 0U);
    (void)relay_sr_note(&sr, 1U, 4U, 0U);
    (void)relay_sr_note(&sr, 7U, 4U, 0U);
    zassert_equal(sr.n, 2U, "");
    zassert_equal(relay_sr_outcome(&sr), RELAY_SR_ALL, "");
}
