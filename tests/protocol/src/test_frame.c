/**
 * @file    test_frame.c
 * @brief   Frame, CRC and COBS (proto_frame.c, copied from the node), checked
 *          against the byte examples of docs/relay_protocol.md section 9.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "proto_defs.h"
#include "proto_frame.h"

ZTEST_SUITE(frame, NULL, NULL, NULL, NULL, NULL);

ZTEST(frame, test_crc16_check_value)
{
    static const uint8_t check[] = "123456789";

    /* CRC-16/CCITT-FALSE check value. */
    zassert_equal(proto_crc16(check, 9U), 0x29B1U, "wrong CRC-16 variant");
}

ZTEST(frame, test_get_version_request_bytes)
{
    /* relay_protocol.md 9: GET_VERSION, seq 5. */
    static const uint8_t expect[] = { 0x06, 0x00, 0x10, 0x05, 0x8f, 0xf0 };
    uint8_t buf[16];
    size_t  len = 0U;

    zassert_equal(proto_frame_build_request(buf, sizeof(buf),
                                            (uint8_t)PROTO_CMD_GET_VERSION,
                                            5U, NULL, 0U, &len),
                  PROTO_FRAME_OK, "build failed");
    zassert_equal(len, sizeof(expect), "length");
    zassert_mem_equal(buf, expect, sizeof(expect), "bytes differ");
}

ZTEST(frame, test_relay_examples_cobs)
{
    /* relay_protocol.md 9: envelope (addr + frame) and COBS on the wire. */
    static const uint8_t env1[]  = { 0x03, 0x06, 0x00, 0x10, 0x05, 0x8f,
                                     0xf0 };
    static const uint8_t wire1[] = { 0x03, 0x03, 0x06, 0x05, 0x10, 0x05,
                                     0x8f, 0xf0 };
    static const uint8_t env2[]  = { 0x00, 0x06, 0x00, 0x86, 0x09, 0x4e,
                                     0x83 };
    static const uint8_t wire2[] = { 0x01, 0x02, 0x06, 0x05, 0x86, 0x09,
                                     0x4e, 0x83 };
    uint8_t out[16];
    uint8_t back[16];
    size_t  len  = 0U;
    size_t  blen = 0U;

    zassert_equal(proto_cobs_encode(env1, sizeof(env1), out, sizeof(out),
                                    &len), PROTO_FRAME_OK, "encode 1");
    zassert_equal(len, sizeof(wire1), "length 1");
    zassert_mem_equal(out, wire1, sizeof(wire1), "bytes 1");
    zassert_equal(proto_cobs_decode(out, len, back, sizeof(back), &blen),
                  PROTO_FRAME_OK, "decode 1");
    zassert_equal(blen, sizeof(env1), "decoded length 1");
    zassert_mem_equal(back, env1, sizeof(env1), "round trip 1");

    zassert_equal(proto_cobs_encode(env2, sizeof(env2), out, sizeof(out),
                                    &len), PROTO_FRAME_OK, "encode 2");
    zassert_equal(len, sizeof(wire2), "length 2");
    zassert_mem_equal(out, wire2, sizeof(wire2), "bytes 2");
}

ZTEST(frame, test_relay_no_node_response)
{
    /* relay_protocol.md 9: NO_NODE (0x20) for REC_STATUS seq 1, after the
     * address byte 0x07. */
    static const uint8_t frame[] = { 0x07, 0x00, 0x23, 0x01, 0x20, 0x1d,
                                     0xbe };
    proto_frame_t f;

    zassert_equal(proto_frame_parse_response(frame, sizeof(frame), &f),
                  PROTO_FRAME_OK, "parse failed");
    zassert_equal(f.id, (uint8_t)PROTO_CMD_REC_STATUS, "id");
    zassert_equal(f.seq, 1U, "seq");
    zassert_equal(f.status, 0x20U, "status");
    zassert_equal(f.payload_len, 0U, "payload");
}

ZTEST(frame, test_parse_rejects_bad_crc_and_len)
{
    uint8_t       frame[] = { 0x07, 0x00, 0x23, 0x01, 0x20, 0x1d, 0xbe };
    proto_frame_t f;

    frame[6] ^= 0x01U;
    zassert_equal(proto_frame_parse_response(frame, sizeof(frame), &f),
                  PROTO_FRAME_ERR_CRC, "bad CRC accepted");
    frame[6] ^= 0x01U;
    zassert_equal(proto_frame_parse_response(frame, sizeof(frame) - 1U, &f),
                  PROTO_FRAME_ERR_LEN, "short frame accepted");
}
