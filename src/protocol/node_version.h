/**
 * @file    node_version.h
 * @brief   Decode the node's GET_VERSION response payload
 *          (SISMO_node protocol.md 5.1).
 *
 * Pure logic, host-tested on native_sim (tests/protocol).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef NODE_VERSION_H
#define NODE_VERSION_H

#include <stddef.h>
#include <stdint.h>

/** GET_VERSION response payload length. */
#define NODE_VERSION_PAYLOAD_LEN    (22U)

/** Length of the extra and git_hash fields on the wire. */
#define NODE_VERSION_STR_LEN        (8U)

typedef struct
{
    uint8_t  major;
    uint8_t  minor;
    uint8_t  patch;
    uint8_t  protocol_version;
    char     extra[NODE_VERSION_STR_LEN + 1U];     /**< NUL-terminated */
    char     git_hash[NODE_VERSION_STR_LEN + 1U];  /**< NUL-terminated */
    uint16_t max_frame_len;
} node_version_t;

/**
 * @brief  Decode a GET_VERSION response payload.
 *
 * @param[in]  payload  Payload after the status byte.
 * @param[in]  len      Payload length; must be NODE_VERSION_PAYLOAD_LEN.
 * @param[out] version  Decoded fields. Zero-padded strings are cut at the
 *                      first NUL; a full 8-byte field is NUL-terminated.
 *
 * @return 0 on success, -EINVAL on a NULL pointer or a wrong length.
 */
int32_t node_version_decode(const uint8_t *payload, size_t len,
                            node_version_t *version);

#endif /* NODE_VERSION_H */
