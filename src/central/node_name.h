/**
 * @file    node_name.h
 * @brief   Parse a SISMO node's advertised name: "SISMO" or "SISMO-<id>".
 *
 * The node advertises "SISMO" while its node_id is 0 and "SISMO-<node_id>"
 * (decimal, no leading zero, 1-254) otherwise (SISMO_node protocol.md 3.2).
 * Pure logic, host-tested on native_sim (tests/protocol).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef NODE_NAME_H
#define NODE_NAME_H

#include <stddef.h>
#include <stdint.h>

/** Highest valid node_id (255 is the relay's "every node" address). */
#define NODE_ID_MAX     (254U)

/**
 * @brief  Parse an advertised name.
 *
 * @param[in]  name     Name bytes, not NUL-terminated (as in advertising).
 * @param[in]  len      Number of bytes.
 * @param[out] node_id  0 for "SISMO", 1-254 for "SISMO-<id>".
 *
 * @return 0 if the name is a SISMO node name, -EINVAL otherwise (including
 *         "SISMO-0", "SISMO-255", leading zeros or trailing characters).
 */
int32_t node_name_parse(const uint8_t *name, size_t len, uint8_t *node_id);

#endif /* NODE_NAME_H */
