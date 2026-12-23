/**
 * @file    node_version.c
 * @brief   Decode the node's GET_VERSION response payload.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <string.h>

#include "node_version.h"
#include "sismo_le.h"

#define NV_OFS_MAJOR    (0U)
#define NV_OFS_MINOR    (1U)
#define NV_OFS_PATCH    (2U)
#define NV_OFS_PROTO    (3U)
#define NV_OFS_EXTRA    (4U)
#define NV_OFS_GIT      (12U)
#define NV_OFS_MAXLEN   (20U)

/* Copy a zero-padded field and terminate it. */
static void prv_copy_str(char *dst, const uint8_t *src)
{
    size_t i;

    for (i = 0U; i < NODE_VERSION_STR_LEN; i++)
    {
        if (src[i] == 0U)
        {
            break;
        }
        dst[i] = (char)src[i];
    }
    dst[i] = '\0';
}

int32_t node_version_decode(const uint8_t *payload, size_t len,
                            node_version_t *version)
{
    if ((payload == NULL) || (version == NULL) ||
        (len != NODE_VERSION_PAYLOAD_LEN))
    {
        return -EINVAL;
    }

    (void)memset(version, 0, sizeof(*version));
    version->major            = payload[NV_OFS_MAJOR];
    version->minor            = payload[NV_OFS_MINOR];
    version->patch            = payload[NV_OFS_PATCH];
    version->protocol_version = payload[NV_OFS_PROTO];
    prv_copy_str(version->extra, &payload[NV_OFS_EXTRA]);
    prv_copy_str(version->git_hash, &payload[NV_OFS_GIT]);
    version->max_frame_len    = le_get_u16(&payload[NV_OFS_MAXLEN]);
    return 0;
}
