/**
 * @file    node_table.c
 * @brief   Node table logic with no Zephyr dependency (step R5). See
 *          node_table.h.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <string.h>

#include "node_table.h"
#include "proto_defs.h"

#define NT_ID_MIN   (1U)
#define NT_ID_MAX   (254U)

static bool prv_addr_eq(const uint8_t *a, uint8_t at, const uint8_t *b,
                        uint8_t bt)
{
    return (at == bt) && (memcmp(a, b, 6U) == 0);
}

/* ---- Node list --------------------------------------------------------- */

int32_t nt_list_set(nt_list_t *l, const uint8_t *ids, size_t count)
{
    size_t i;
    size_t j;

    if ((l == NULL) || (count > NT_LIST_MAX) ||
        ((ids == NULL) && (count > 0U)))
    {
        return -EINVAL;
    }
    for (i = 0U; i < count; i++)
    {
        if ((ids[i] < NT_ID_MIN) || (ids[i] > NT_ID_MAX))
        {
            return -EINVAL;
        }
        for (j = 0U; j < i; j++)
        {
            if (ids[j] == ids[i])
            {
                return -EINVAL;
            }
        }
    }
    l->count = (uint8_t)count;
    if (count > 0U)
    {
        (void)memcpy(l->id, ids, count);
    }
    return 0;
}

bool nt_list_allows(const nt_list_t *l, uint8_t node_id)
{
    uint32_t i;
    bool     ok = false;

    if ((l == NULL) || (node_id < NT_ID_MIN) || (node_id > NT_ID_MAX))
    {
        return false;
    }
    if (l->count == 0U)
    {
        return true;
    }
    for (i = 0U; (i < (uint32_t)l->count) && !ok; i++)
    {
        ok = (l->id[i] == node_id);
    }
    return ok;
}

size_t nt_list_store(const nt_list_t *l, uint8_t *out, size_t cap)
{
    if ((l == NULL) || (out == NULL) || (cap < (1U + (size_t)l->count)))
    {
        return 0U;
    }
    out[0] = l->count;
    if (l->count > 0U)
    {
        (void)memcpy(&out[1], l->id, l->count);
    }
    return 1U + (size_t)l->count;
}

int32_t nt_list_load(nt_list_t *l, const uint8_t *in, size_t len)
{
    if (l == NULL)
    {
        return -EINVAL;
    }
    l->count = 0U;
    if ((in == NULL) || (len < 1U) || (len != (1U + (size_t)in[0])))
    {
        return -EINVAL;
    }
    return nt_list_set(l, &in[1], in[0]);
}

/* ---- Duplicates -------------------------------------------------------- */

void nt_dups_init(nt_dups_t *d)
{
    if (d != NULL)
    {
        (void)memset(d, 0, sizeof(*d));
    }
}

void nt_dup_seen(nt_dups_t *d, uint8_t node_id, const uint8_t *addr,
                 uint8_t addr_type, uint32_t now_ms)
{
    nt_dup_t *e = NULL;
    uint32_t  i;

    if ((d == NULL) || (addr == NULL))
    {
        return;
    }
    for (i = 0U; (i < NT_DUP_MAX) && (e == NULL); i++)
    {
        if (d->e[i].used &&
            prv_addr_eq(d->e[i].addr, d->e[i].addr_type, addr, addr_type))
        {
            e = &d->e[i];
        }
    }
    for (i = 0U; (i < NT_DUP_MAX) && (e == NULL); i++)
    {
        if (!d->e[i].used)
        {
            e = &d->e[i];
        }
    }
    if (e == NULL)
    {
        e = &d->e[0];
        for (i = 1U; i < NT_DUP_MAX; i++)
        {
            if ((now_ms - d->e[i].last_ms) > (now_ms - e->last_ms))
            {
                e = &d->e[i];
            }
        }
    }
    e->used      = true;
    e->node_id   = node_id;
    (void)memcpy(e->addr, addr, 6U);
    e->addr_type = addr_type;
    e->last_ms   = now_ms;
}

void nt_dup_expire(nt_dups_t *d, uint32_t now_ms)
{
    uint32_t i;

    if (d == NULL)
    {
        return;
    }
    for (i = 0U; i < NT_DUP_MAX; i++)
    {
        if (d->e[i].used && ((now_ms - d->e[i].last_ms) >= NT_DUP_KEEP_MS))
        {
            d->e[i].used = false;
        }
    }
}

void nt_dup_forget(nt_dups_t *d, const uint8_t *addr, uint8_t addr_type)
{
    uint32_t i;

    if ((d == NULL) || (addr == NULL))
    {
        return;
    }
    for (i = 0U; i < NT_DUP_MAX; i++)
    {
        if (d->e[i].used &&
            prv_addr_eq(d->e[i].addr, d->e[i].addr_type, addr, addr_type))
        {
            d->e[i].used = false;
        }
    }
}

size_t nt_dup_list(const nt_dups_t *d, nt_dup_t *out, size_t cap)
{
    size_t   n = 0U;
    uint32_t i;

    if ((d == NULL) || (out == NULL))
    {
        return 0U;
    }
    for (i = 0U; (i < NT_DUP_MAX) && (n < cap); i++)
    {
        if (d->e[i].used)
        {
            out[n] = d->e[i];
            n++;
        }
    }
    return n;
}

/* ---- Seen once per scan ------------------------------------------------ */

void nt_seen_reset(nt_seen_t *s)
{
    if (s != NULL)
    {
        (void)memset(s, 0, sizeof(*s));
    }
}

bool nt_seen_first(nt_seen_t *s, const uint8_t *addr, uint8_t addr_type)
{
    nt_seen_entry_t *e;
    uint32_t         i;

    if ((s == NULL) || (addr == NULL))
    {
        return false;
    }
    for (i = 0U; i < s->count; i++)
    {
        if (prv_addr_eq(s->e[i].addr, s->e[i].addr_type, addr, addr_type))
        {
            return false;
        }
    }
    /* Not seen: remember it; when full, replace the oldest (a device
     * that old may then be reported twice in a very crowded scan). */
    if (s->count < NT_SEEN_MAX)
    {
        e = &s->e[s->count];
        s->count++;
    }
    else
    {
        e       = &s->e[s->next];
        s->next = (s->next + 1U) % NT_SEEN_MAX;
    }
    (void)memcpy(e->addr, addr, 6U);
    e->addr_type = addr_type;
    return true;
}

/* ---- Wheel check ------------------------------------------------------- */

uint8_t nt_wheel_clash(const nt_wheel_t *nodes, size_t count,
                       uint8_t node_id, uint8_t wheel)
{
    size_t i;

    if ((nodes == NULL) || (wheel == 0U) || (wheel > NT_WHEEL_MAX))
    {
        return 0U;
    }
    for (i = 0U; i < count; i++)
    {
        if ((nodes[i].node_id != node_id) && (nodes[i].wheel == wheel))
        {
            return nodes[i].node_id;
        }
    }
    return 0U;
}

/* ---- Interval policy --------------------------------------------------- */

bool nt_accept_param_req(uint8_t dl_node, uint8_t node_id)
{
    return (dl_node == 0U) || (dl_node == node_id);
}

void nt_interval_for(uint8_t dl_node, uint16_t *min, uint16_t *max)
{
    if ((min == NULL) || (max == NULL))
    {
        return;
    }
    if (dl_node != 0U)
    {
        *min = NT_ITV_OTHER;
        *max = NT_ITV_OTHER;
    }
    else
    {
        *min = NT_ITV_IDLE_MIN;
        *max = NT_ITV_IDLE_MAX;
    }
}

/* ---- Recording state and node sync (step R6) --------------------------- */

void nt_rec_init(nt_rec_t *r)
{
    if (r != NULL)
    {
        (void)memset(r, 0, sizeof(*r));
    }
}

bool nt_rec_any(const nt_rec_t *r)
{
    bool     any = false;
    uint32_t i;

    for (i = 0U; (r != NULL) && (i < NT_REC_MAX) && !any; i++)
    {
        any = (r->id[i] != 0U);
    }
    return any;
}

bool nt_rec_set(nt_rec_t *r, uint8_t node_id, bool recording)
{
    bool     before;
    int32_t  have = -1;
    int32_t  free_i = -1;
    uint32_t i;

    if ((r == NULL) || (node_id == 0U))
    {
        return false;
    }
    before = nt_rec_any(r);
    for (i = 0U; i < NT_REC_MAX; i++)
    {
        if (r->id[i] == node_id)
        {
            have = (int32_t)i;
        }
        else if ((r->id[i] == 0U) && (free_i < 0))
        {
            free_i = (int32_t)i;
        }
        else
        {
            /* another node */
        }
    }
    if (!recording && (have >= 0))
    {
        r->id[have] = 0U;
    }
    else if (recording && (have < 0) && (free_i >= 0))
    {
        r->id[free_i] = node_id;
    }
    else
    {
        /* no change, or no room */
    }
    return before != nt_rec_any(r);
}

bool nt_rec_from_response(uint8_t id, uint8_t status, const uint8_t *payload,
                          uint16_t len, bool *recording)
{
    bool told = false;

    if (recording == NULL)
    {
        return false;
    }
    if (id == (uint8_t)PROTO_CMD_REC_STATUS)
    {
        if ((status == (uint8_t)PROTO_ST_OK) && (payload != NULL) &&
            (len >= 1U))
        {
            /* 1 recording, 2 waiting for start_at_us (relay_protocol 7) */
            *recording = (payload[0] == 1U) || (payload[0] == 2U);
            told = true;
        }
    }
    else if ((id == (uint8_t)PROTO_CMD_REC_START) ||
             (id == (uint8_t)PROTO_CMD_REC_START_ALL))
    {
        if ((status == (uint8_t)PROTO_ST_OK) ||
            (status == (uint8_t)PROTO_ST_RECORDING))
        {
            *recording = true;
            told = true;
        }
    }
    else if (id == (uint8_t)PROTO_CMD_REC_STOP)
    {
        if ((status == (uint8_t)PROTO_ST_OK) ||
            (status == (uint8_t)PROTO_ST_NOT_RECORDING))
        {
            *recording = false;
            told = true;
        }
    }
    else
    {
        /* says nothing about recording */
    }
    return told;
}

bool nt_parse_get_time(const uint8_t *payload, uint16_t len, int64_t *now_us,
                       uint8_t *sync_state)
{
    uint64_t v = 0U;
    uint32_t i;

    if ((payload == NULL) || (now_us == NULL) || (sync_state == NULL) ||
        (len < NT_GET_TIME_LEN))
    {
        return false;
    }
    for (i = 0U; i < 8U; i++)
    {
        v |= ((uint64_t)payload[i]) << (8U * i);
    }
    *now_us     = (int64_t)v;
    *sync_state = payload[8];
    return true;
}
