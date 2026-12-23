/**
 * @file    node_name.c
 * @brief   Parse a SISMO node's advertised name: "SISMO" or "SISMO-<id>".
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <string.h>

#include "node_name.h"

#define NODE_NAME_BASE      "SISMO"
#define NODE_NAME_BASE_LEN  (5U)
#define NODE_NAME_SEP       ((uint8_t)'-')
#define NODE_ID_DIGITS_MAX  (3U)

int32_t node_name_parse(const uint8_t *name, size_t len, uint8_t *node_id)
{
    uint32_t value = 0U;
    size_t   i;

    if ((name == NULL) || (node_id == NULL) || (len < NODE_NAME_BASE_LEN) ||
        (memcmp(name, NODE_NAME_BASE, NODE_NAME_BASE_LEN) != 0))
    {
        return -EINVAL;
    }
    if (len == NODE_NAME_BASE_LEN)
    {
        *node_id = 0U;
        return 0;
    }

    /* "SISMO-" then 1 to 3 digits, the first one not 0. */
    if ((name[NODE_NAME_BASE_LEN] != NODE_NAME_SEP) ||
        (len < (NODE_NAME_BASE_LEN + 2U)) ||
        (len > (NODE_NAME_BASE_LEN + 1U + NODE_ID_DIGITS_MAX)) ||
        (name[NODE_NAME_BASE_LEN + 1U] == (uint8_t)'0'))
    {
        return -EINVAL;
    }
    for (i = NODE_NAME_BASE_LEN + 1U; i < len; i++)
    {
        if ((name[i] < (uint8_t)'0') || (name[i] > (uint8_t)'9'))
        {
            return -EINVAL;
        }
        value = (value * 10U) + (uint32_t)(name[i] - (uint8_t)'0');
    }
    if (value > NODE_ID_MAX)
    {
        return -EINVAL;
    }

    *node_id = (uint8_t)value;
    return 0;
}
