/**
 * @file    test_node.c
 * @brief   Node name parser and GET_VERSION decoder.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "node_name.h"
#include "node_version.h"

ZTEST_SUITE(node, NULL, NULL, NULL, NULL, NULL);

static int32_t prv_parse(const char *name, uint8_t *id)
{
    return node_name_parse((const uint8_t *)name, strlen(name), id);
}

ZTEST(node, test_name_valid)
{
    uint8_t id = 0xAAU;

    zassert_equal(prv_parse("SISMO", &id), 0, "SISMO");
    zassert_equal(id, 0U, "SISMO is node 0");
    zassert_equal(prv_parse("SISMO-1", &id), 0, "SISMO-1");
    zassert_equal(id, 1U, "id 1");
    zassert_equal(prv_parse("SISMO-42", &id), 0, "SISMO-42");
    zassert_equal(id, 42U, "id 42");
    zassert_equal(prv_parse("SISMO-254", &id), 0, "SISMO-254");
    zassert_equal(id, 254U, "id 254");
}

ZTEST(node, test_name_invalid)
{
    static const char *const bad[] = {
        "", "SISM", "sismo", "SISMO-", "SISMO-0", "SISMO-01", "SISMO-255",
        "SISMO-999", "SISMO-1000", "SISMO-1a", "SISMO_1", "SISMOX",
        "SISMO receiver", "XSISMO-1",
    };
    uint8_t id = 0xAAU;

    for (size_t i = 0U; i < ARRAY_SIZE(bad); i++)
    {
        zassert_equal(prv_parse(bad[i], &id), -EINVAL, "accepted \"%s\"",
                      bad[i]);
    }
    zassert_equal(id, 0xAAU, "node_id written on failure");
    zassert_equal(node_name_parse(NULL, 5U, &id), -EINVAL, "NULL name");
}

ZTEST(node, test_version_decode)
{
    /* 0.1.0, protocol 1, "dev", "1234abcd" (a full 8-byte field), 495. */
    static const uint8_t p[NODE_VERSION_PAYLOAD_LEN] = {
        0x00, 0x01, 0x00, 0x01,
        'd', 'e', 'v', 0, 0, 0, 0, 0,
        '1', '2', '3', '4', 'a', 'b', 'c', 'd',
        0xEF, 0x01,
    };
    node_version_t v;

    zassert_equal(node_version_decode(p, sizeof(p), &v), 0, "decode");
    zassert_equal(v.major, 0U, "major");
    zassert_equal(v.minor, 1U, "minor");
    zassert_equal(v.patch, 0U, "patch");
    zassert_equal(v.protocol_version, 1U, "protocol");
    zassert_str_equal(v.extra, "dev", "extra");
    zassert_str_equal(v.git_hash, "1234abcd", "git hash");
    zassert_equal(v.max_frame_len, 495U, "max frame");
}

ZTEST(node, test_version_bad_length)
{
    uint8_t        p[NODE_VERSION_PAYLOAD_LEN + 1U] = { 0 };
    node_version_t v;

    zassert_equal(node_version_decode(p, NODE_VERSION_PAYLOAD_LEN - 1U, &v),
                  -EINVAL, "short accepted");
    zassert_equal(node_version_decode(p, sizeof(p), &v), -EINVAL,
                  "long accepted");
    zassert_equal(node_version_decode(NULL, NODE_VERSION_PAYLOAD_LEN, &v),
                  -EINVAL, "NULL accepted");
}
