/**
 * @file    relay_core.c
 * @brief   Relay protocol logic with no Zephyr dependency (step R4,
 *          docs/relay_protocol.md). See relay_core.h.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <string.h>

#include "proto_defs.h"
#include "proto_frame.h"
#include "relay_core.h"
#include "sismo_le.h"

/* ---- Envelope ---------------------------------------------------------- */

int32_t relay_env_parse(const uint8_t *env, size_t len, relay_env_t *out)
{
    proto_frame_t f;

    if ((env == NULL) || (out == NULL) || (len < (1U + PROTO_REQ_OVERHEAD)))
    {
        return -EINVAL;
    }
    /* The frame's own len and CRC; the envelope length must match. */
    if (proto_frame_parse_request(&env[1], len - 1U, &f) != PROTO_FRAME_OK)
    {
        return -EINVAL;
    }
    out->addr        = env[0];
    out->frame       = &env[1];
    out->frame_len   = (uint16_t)(len - 1U);
    out->id          = f.id;
    out->seq         = f.seq;
    out->payload     = f.payload;
    out->payload_len = f.payload_len;
    return 0;
}

int32_t relay_env_encode(const uint8_t *env, size_t env_len, uint8_t *out,
                         size_t cap, size_t *out_len)
{
    size_t n = 0U;

    if ((env == NULL) || (out == NULL) || (out_len == NULL) ||
        (env_len == 0U) || (cap < RELAY_WIRE_LEN(env_len)))
    {
        return -EINVAL;
    }
    out[0] = 0x00U;
    if (proto_cobs_encode(env, env_len, &out[1], cap - 2U, &n) !=
        PROTO_FRAME_OK)
    {
        return -EINVAL;
    }
    out[1U + n] = 0x00U;
    *out_len    = n + 2U;
    return 0;
}

int32_t relay_env_response(uint8_t addr, uint8_t id, uint8_t seq,
                           uint8_t status, const uint8_t *payload,
                           uint16_t payload_len, uint8_t *env, size_t cap,
                           size_t *env_len)
{
    size_t flen = 0U;

    if ((env == NULL) || (env_len == NULL) ||
        ((payload == NULL) && (payload_len > 0U)) ||
        (cap < (1U + (size_t)payload_len + PROTO_RSP_OVERHEAD)))
    {
        return -EINVAL;
    }
    env[0] = addr;
    if (payload_len > 0U)
    {
        (void)memmove(&env[1U + PROTO_RSP_HDR_LEN], payload,
                      (size_t)payload_len);
    }
    if (proto_frame_finish(&env[1], cap - 1U, id, seq, status, payload_len,
                           &flen) != PROTO_FRAME_OK)
    {
        return -EINVAL;
    }
    *env_len = flen + 1U;
    return 0;
}

/* ---- Routing rules ----------------------------------------------------- */

bool relay_all_allowed(uint8_t id)
{
    bool ok;

    /* Closed list (section 4.3): anything not named here is refused,
     * including IDs added to the node protocol later. */
    switch (id)
    {
        case PROTO_CMD_REC_START_ALL:
        case PROTO_CMD_REC_STOP:
        case PROTO_CMD_REC_STATUS:
        case PROTO_CMD_GET_TIME:
        case PROTO_CMD_SET_PREVIEW:
        case PROTO_CMD_SET_RATE:
        case PROTO_CMD_SET_RANGE:
        case PROTO_CMD_GET_VERSION:
        case PROTO_CMD_GET_BATTERY:
        case PROTO_CMD_GET_ENVIRONMENT:
        case PROTO_CMD_GET_RATE:
        case PROTO_CMD_GET_RANGE:
        case PROTO_CMD_GET_PREVIEW:
        case PROTO_CMD_GET_IDENTITY:
        case PROTO_CMD_SELF_TEST:
        case PROTO_CMD_SESS_LIST:
            ok = true;
            break;
        default:
            ok = false;
            break;
    }
    return ok;
}

uint8_t relay_check_node_request(const relay_env_t *env)
{
    uint8_t st = 0U;

    if (env == NULL)
    {
        st = RELAY_ST_REFUSED;
    }
    else if ((env->id == (uint8_t)PROTO_CMD_SYNC_BEACON) ||
             (env->frame_len > RELAY_REQ_MAX))
    {
        st = RELAY_ST_REFUSED;
    }
    else if ((env->addr == RELAY_ADDR_ALL) && !relay_all_allowed(env->id))
    {
        st = RELAY_ST_REFUSED;
    }
    else
    {
        /* forward */
    }
    return st;
}

/* ---- Requests in flight ------------------------------------------------ */

static relay_track_entry_t *prv_track_find(relay_track_t *t, uint8_t node_id,
                                           uint8_t id, uint8_t seq)
{
    relay_track_entry_t *found = NULL;
    uint32_t             i;

    for (i = 0U; (i < RELAY_TRACK_MAX) && (found == NULL); i++)
    {
        if (t->e[i].used && (t->e[i].node_id == node_id) &&
            (t->e[i].id == id) && (t->e[i].seq == seq))
        {
            found = &t->e[i];
        }
    }
    return found;
}

void relay_track_init(relay_track_t *t)
{
    if (t != NULL)
    {
        (void)memset(t, 0, sizeof(*t));
    }
}

int32_t relay_track_add(relay_track_t *t, uint8_t node_id, uint8_t id,
                        uint8_t seq, uint32_t now_ms)
{
    relay_track_entry_t *e;
    uint32_t             i;

    if (t == NULL)
    {
        return -EINVAL;
    }
    e = prv_track_find(t, node_id, id, seq);
    for (i = 0U; (i < RELAY_TRACK_MAX) && (e == NULL); i++)
    {
        if (!t->e[i].used)
        {
            e = &t->e[i];
        }
    }
    if (e == NULL)
    {
        return -ENOMEM;
    }
    e->used    = true;
    e->node_id = node_id;
    e->id      = id;
    e->seq     = seq;
    e->t_ms    = now_ms;
    return 0;
}

bool relay_track_has(const relay_track_t *t, uint8_t node_id, uint8_t id,
                     uint8_t seq)
{
    uint32_t i;
    bool     has = false;

    if (t == NULL)
    {
        return false;
    }
    for (i = 0U; (i < RELAY_TRACK_MAX) && !has; i++)
    {
        has = t->e[i].used && (t->e[i].node_id == node_id) &&
              (t->e[i].id == id) && (t->e[i].seq == seq);
    }
    return has;
}

bool relay_track_take(relay_track_t *t, uint8_t node_id, uint8_t id,
                      uint8_t seq)
{
    relay_track_entry_t *e;

    if (t == NULL)
    {
        return false;
    }
    e = prv_track_find(t, node_id, id, seq);
    if (e != NULL)
    {
        e->used = false;
    }
    return (e != NULL);
}

uint32_t relay_track_expire(relay_track_t *t, uint32_t now_ms)
{
    uint32_t i;
    uint32_t n = 0U;

    if (t == NULL)
    {
        return 0U;
    }
    for (i = 0U; i < RELAY_TRACK_MAX; i++)
    {
        /* Unsigned difference: correct across the 32-bit wrap. */
        if (t->e[i].used && ((now_ms - t->e[i].t_ms) >= RELAY_INFLIGHT_MS))
        {
            t->e[i].used = false;
            n++;
        }
    }
    return n;
}

bool relay_track_pop_node(relay_track_t *t, uint8_t node_id,
                          relay_track_entry_t *out)
{
    uint32_t i;

    if ((t == NULL) || (out == NULL))
    {
        return false;
    }
    for (i = 0U; i < RELAY_TRACK_MAX; i++)
    {
        if (t->e[i].used && (t->e[i].node_id == node_id))
        {
            *out         = t->e[i];
            t->e[i].used = false;
            return true;
        }
    }
    return false;
}

/* ---- Download ---------------------------------------------------------- */

void relay_dl_init(relay_dl_t *dl)
{
    if (dl != NULL)
    {
        dl->node_id = 0U;
        dl->last_ms = 0U;
    }
}

uint8_t relay_dl_check(const relay_dl_t *dl, uint8_t node_id)
{
    if ((dl != NULL) && (dl->node_id != 0U) && (dl->node_id != node_id))
    {
        return RELAY_ST_DL_ACTIVE;
    }
    return 0U;
}

void relay_dl_begin(relay_dl_t *dl, uint8_t node_id, uint32_t now_ms)
{
    if ((dl != NULL) && (relay_dl_check(dl, node_id) == 0U))
    {
        dl->node_id = node_id;
        dl->last_ms = now_ms;
    }
}

void relay_dl_response(relay_dl_t *dl, uint8_t node_id, uint8_t status,
                       uint32_t now_ms)
{
    if ((dl == NULL) || (dl->node_id != node_id))
    {
        return;
    }
    if (status == (uint8_t)PROTO_ST_OK)
    {
        dl->last_ms = now_ms;
    }
    else
    {
        dl->node_id = 0U;
    }
}

void relay_dl_chunk(relay_dl_t *dl, uint8_t node_id, uint32_t now_ms)
{
    if ((dl != NULL) && (dl->node_id == node_id))
    {
        dl->last_ms = now_ms;
    }
}

void relay_dl_end(relay_dl_t *dl, uint8_t node_id)
{
    if ((dl != NULL) && (dl->node_id == node_id))
    {
        dl->node_id = 0U;
    }
}

bool relay_dl_expire(relay_dl_t *dl, uint32_t now_ms)
{
    if ((dl != NULL) && (dl->node_id != 0U) &&
        ((now_ms - dl->last_ms) >= RELAY_INFLIGHT_MS))
    {
        dl->node_id = 0U;
        return true;
    }
    return false;
}

/* ---- Receiver payloads ------------------------------------------------- */

static void prv_put_str8(uint8_t *out, const char *s)
{
    size_t n = 0U;

    (void)memset(out, 0, 8U);
    if (s != NULL)
    {
        while ((n < 8U) && (s[n] != '\0'))
        {
            out[n] = (uint8_t)s[n];
            n++;
        }
    }
}

uint16_t relay_pack_version(const relay_version_t *v, uint8_t *out)
{
    if ((v == NULL) || (out == NULL))
    {
        return 0U;
    }
    out[0] = v->major;
    out[1] = v->minor;
    out[2] = v->patch;
    out[3] = (uint8_t)RELAY_PROTOCOL_VERSION;
    prv_put_str8(&out[4], v->extra);
    prv_put_str8(&out[12], v->git_hash);
    le_put_u16(&out[20], (uint16_t)RELAY_ENV_IN_MAX);
    out[22] = (uint8_t)RELAY_MAX_NODES;
    return (uint16_t)RELAY_VERSION_PAYLOAD_LEN;
}

uint16_t relay_pack_status(const relay_status_t *st, uint8_t *out,
                           size_t cap)
{
    size_t   need;
    size_t   o = 0U;
    uint32_t i;
    const relay_node_entry_t *n;

    if ((st == NULL) || (out == NULL) || (st->count > RELAY_MAX_NODES) ||
        (st->dup_count > RELAY_MAX_DUPS) ||
        (st->refused_count > RELAY_MAX_REFUSED))
    {
        return 0U;
    }
    if (st->last_len > sizeof(st->last))
    {
        return 0U;
    }
    need = 5U + ((size_t)st->count * RELAY_NODE_ENTRY_LEN) +
           ((size_t)st->dup_count * RELAY_DUP_ENTRY_LEN) +
           (size_t)st->last_len + 1U +
           ((size_t)st->refused_count * RELAY_REFUSED_ENTRY_LEN);
    if (cap < need)
    {
        return 0U;
    }
    out[o] = st->clock_state;
    o++;
    out[o] = st->scanning;
    o++;
    out[o] = st->count;
    o++;
    for (i = 0U; i < (uint32_t)st->count; i++)
    {
        n = &st->node[i];
        out[o]      = n->slot;
        out[o + 1U] = n->node_id;
        out[o + 2U] = n->wheel;
        out[o + 3U] = n->link_state;
        (void)memcpy(&out[o + 4U], n->bt_addr, 6U);
        out[o + 10U] = n->bt_addr_type;
        out[o + 11U] = (uint8_t)n->rssi_dbm;
        le_put_u16(&out[o + 12U], n->interval_1250us);
        out[o + 14U] = n->phy;
        le_put_u16(&out[o + 15U], n->att_mtu);
        le_put_u32(&out[o + 17U], n->events_forwarded);
        le_put_u32(&out[o + 21U], n->events_dropped);
        out[o + 25U] = n->sync_state;
        out[o + 26U] = n->security;
        o += RELAY_NODE_ENTRY_LEN;
    }
    out[o] = st->dup_count;
    o++;
    for (i = 0U; i < (uint32_t)st->dup_count; i++)
    {
        out[o] = st->dup[i].node_id;
        (void)memcpy(&out[o + 1U], st->dup[i].bt_addr, 6U);
        out[o + 7U] = st->dup[i].bt_addr_type;
        o += RELAY_DUP_ENTRY_LEN;
    }
    out[o] = st->last_len;
    o++;
    (void)memcpy(&out[o], st->last, st->last_len);
    o += st->last_len;
    out[o] = st->refused_count;
    o++;
    for (i = 0U; i < (uint32_t)st->refused_count; i++)
    {
        out[o] = st->refused[i].node_id;
        (void)memcpy(&out[o + 1U], st->refused[i].bt_addr, 6U);
        out[o + 7U] = st->refused[i].bt_addr_type;
        out[o + 8U] = st->refused[i].pair_error;
        o += RELAY_REFUSED_ENTRY_LEN;
    }
    return (uint16_t)o;
}

uint16_t relay_pack_node_state(uint8_t node_id, uint8_t slot,
                               uint8_t link_state, uint8_t reason,
                               uint8_t wheel, uint8_t sync_state,
                               uint8_t security, uint8_t pair_error,
                               uint8_t *out)
{
    if (out == NULL)
    {
        return 0U;
    }
    out[0] = node_id;
    out[1] = slot;
    out[2] = link_state;
    out[3] = reason;
    out[4] = wheel;
    out[5] = sync_state;
    out[6] = security;
    out[7] = pair_error;
    return (uint16_t)RELAY_NODE_STATE_LEN;
}

uint16_t relay_pack_bonds(const relay_bond_t *b, size_t count, uint8_t *out)
{
    size_t o = 2U;
    size_t i;

    if ((out == NULL) || (count > RELAY_BONDS_MAX) ||
        ((b == NULL) && (count > 0U)))
    {
        return 0U;
    }
    out[0] = (uint8_t)count;
    out[1] = (uint8_t)RELAY_BONDS_MAX;
    for (i = 0U; i < count; i++)
    {
        (void)memcpy(&out[o], b[i].bt_addr, 6U);
        out[o + 6U] = b[i].bt_addr_type;
        out[o + 7U] = b[i].node_id;
        o += RELAY_BOND_ENTRY_LEN;
    }
    return (uint16_t)o;
}

uint8_t relay_parse_unpair(const uint8_t *payload, uint16_t len,
                           uint8_t *addr, uint8_t *type)
{
    if ((payload == NULL) || (addr == NULL) || (type == NULL) || (len != 7U))
    {
        return (uint8_t)PROTO_ST_BAD_LENGTH;
    }
    if ((payload[6] > 1U) && (payload[6] != RELAY_UNPAIR_ALL))
    {
        return (uint8_t)PROTO_ST_BAD_PARAM;
    }
    (void)memcpy(addr, payload, 6U);
    *type = payload[6];
    return 0U;
}

uint16_t relay_pack_scan_result(const uint8_t *bt_addr, uint8_t addr_type,
                                int8_t rssi_dbm, uint8_t node_id,
                                uint8_t flags, const uint8_t *name,
                                size_t name_len, uint8_t *out)
{
    size_t n = (name_len < RELAY_SCAN_NAME_LEN) ? name_len :
                                                  RELAY_SCAN_NAME_LEN;

    if ((bt_addr == NULL) || (out == NULL) ||
        ((name == NULL) && (name_len > 0U)))
    {
        return 0U;
    }
    (void)memcpy(out, bt_addr, 6U);
    out[6] = addr_type;
    out[7] = (uint8_t)rssi_dbm;
    out[8] = node_id;
    out[9] = flags;
    (void)memset(&out[10], 0, RELAY_SCAN_NAME_LEN);
    if (n > 0U)
    {
        (void)memcpy(&out[10], name, n);
    }
    return (uint16_t)RELAY_SCAN_RESULT_LEN;
}

uint8_t relay_parse_set_nodes(const uint8_t *payload, uint16_t len,
                              const uint8_t **ids, uint8_t *count)
{
    if ((payload == NULL) || (ids == NULL) || (count == NULL) ||
        (len < 1U) || (payload[0] > RELAY_NODES_MAX) ||
        (len != (uint16_t)(1U + payload[0])))
    {
        return (uint8_t)PROTO_ST_BAD_LENGTH;
    }
    *count = payload[0];
    *ids   = &payload[1];
    return 0U;
}

uint8_t relay_parse_scan(const uint8_t *payload, uint16_t len,
                         uint16_t *duration_s)
{
    if ((payload == NULL) || (duration_s == NULL) || (len != 2U))
    {
        return (uint8_t)PROTO_ST_BAD_LENGTH;
    }
    *duration_s = le_get_u16(payload);
    return 0U;
}

/* ---- Clock commands (step R6) ------------------------------------------ */

uint8_t relay_parse_set_time(const uint8_t *payload, uint16_t len,
                             relay_set_time_t *out)
{
    if ((payload == NULL) || (out == NULL) ||
        (len != RELAY_SET_TIME_REQ_LEN))
    {
        return (uint8_t)PROTO_ST_BAD_LENGTH;
    }
    out->utc_us      = le_get_i64(&payload[0]);
    out->mode        = payload[8];
    out->q.fix_type  = payload[9];
    out->q.num_sv    = payload[10];
    out->q.gps_flags = payload[11];
    out->q.t_acc_ns  = le_get_u32(&payload[12]);
    return 0U;
}

uint16_t relay_pack_set_time(const rc_set_rsp_t *r, uint8_t *out)
{
    if ((r == NULL) || (out == NULL))
    {
        return 0U;
    }
    le_put_i32(&out[0], r->offset_us);
    out[4] = r->applied;
    out[5] = r->gps_quality;
    return (uint16_t)RELAY_SET_TIME_RSP_LEN;
}

uint16_t relay_pack_get_time(const rc_info_t *i, uint8_t *out)
{
    if ((i == NULL) || (out == NULL))
    {
        return 0U;
    }
    le_put_i64(&out[0], i->now_us);
    out[8]  = i->clock_state;
    out[9]  = i->time_source;
    out[10] = i->hold_flags;
    le_put_u32(&out[11], i->ms_since_gps);
    le_put_i32(&out[15], i->last_offset_us);
    le_put_i32(&out[19], i->max_offset_us);
    le_put_i32(&out[23], i->rate_ppb);
    out[27] = i->gps_quality;
    out[28] = i->gps_good_run;
    return (uint16_t)RELAY_GET_TIME_LEN;
}

/* ---- Arrival stamps (step R6) ------------------------------------------ */

void relay_stamp_init(relay_stamp_t *s)
{
    if (s != NULL)
    {
        (void)memset(s, 0, sizeof(*s));
    }
}

void relay_stamp_put(relay_stamp_t *s, const uint8_t *b, size_t n,
                     int64_t t_us)
{
    size_t i;

    if ((s == NULL) || (b == NULL))
    {
        return;
    }
    for (i = 0U; i < n; i++)
    {
        if (b[i] == 0U)
        {
            s->t_us[s->put % RELAY_STAMP_N] = t_us;
            s->put++;
        }
    }
}

bool relay_stamp_take(relay_stamp_t *s, int64_t *t_us)
{
    bool ok = false;

    if ((s == NULL) || (t_us == NULL) || (s->put == s->taken))
    {
        return false;   /* a 0x00 the ISR did not stamp: none to take */
    }
    /* Each 0x00 takes its own index; one overwritten by a later 0x00
     * (thread more than RELAY_STAMP_N behind) is lost. */
    if ((s->put - s->taken) <= RELAY_STAMP_N)
    {
        *t_us = s->t_us[s->taken % RELAY_STAMP_N];
        ok = true;
    }
    s->taken++;
    return ok;
}

/* ---- Retry rule -------------------------------------------------------- */

bool relay_dedup_check(const relay_dedup_t *d, uint8_t id, uint8_t seq,
                       uint32_t now_ms, uint8_t *status)
{
    bool repeat;

    if ((d == NULL) || (status == NULL))
    {
        return false;
    }
    repeat = d->used && (d->id == id) && (d->seq == seq) &&
             ((now_ms - d->t_ms) < RELAY_INFLIGHT_MS);
    if (repeat)
    {
        *status = d->status;
    }
    return repeat;
}

void relay_dedup_store(relay_dedup_t *d, uint8_t id, uint8_t seq,
                       uint8_t status, uint32_t now_ms)
{
    if (d != NULL)
    {
        d->used   = true;
        d->id     = id;
        d->seq    = seq;
        d->status = status;
        d->t_ms   = now_ms;
        d->pl_len = 0U;
    }
}

void relay_dedup_store_payload(relay_dedup_t *d, const uint8_t *pl,
                               uint16_t len)
{
    uint16_t n = len;

    if ((d == NULL) || (pl == NULL))
    {
        return;
    }
    if (n > RELAY_DEDUP_PL_MAX)
    {
        n = RELAY_DEDUP_PL_MAX;
    }
    (void)memcpy(d->pl, pl, n);
    d->pl_len = n;
}

const uint8_t *relay_dedup_payload(const relay_dedup_t *d, uint16_t *len)
{
    if ((d == NULL) || (len == NULL))
    {
        return NULL;
    }
    *len = d->pl_len;
    return d->pl;
}

/* ---- REC_START_ALL to every node (section 4.3, RP-14) ------------------ */

bool relay_start_all_parse(const uint8_t *payload, uint16_t len,
                           uint8_t *flags, int64_t *start_at_us)
{
    bool ok = true;

    if ((payload == NULL) || (flags == NULL) || (start_at_us == NULL))
    {
        return false;
    }
    if (len == 29U)
    {
        *flags       = payload[20];
        *start_at_us = le_get_i64(&payload[21]);
    }
    else if (len == 28U)
    {
        *flags       = 0U;
        *start_at_us = le_get_i64(&payload[20]);
    }
    else
    {
        ok = false;
    }
    return ok;
}

bool relay_start_too_soon(int64_t start_at_us, int64_t utc_now_us)
{
    return (start_at_us != 0) &&
           ((start_at_us - utc_now_us) < RELAY_START_MARGIN_US);
}

bool relay_start_too_late(int64_t start_at_us, int64_t utc_now_us)
{
    return (start_at_us != 0) &&
           ((start_at_us - utc_now_us) < RELAY_START_LATE_US);
}

static const relay_sc_node_t *prv_sc_find(const relay_sc_node_t *v, size_t n,
                                          uint8_t node_id)
{
    size_t i;

    for (i = 0U; i < n; i++)
    {
        if (v[i].node_id == node_id)
        {
            return &v[i];
        }
    }
    return NULL;
}

void relay_sc_begin(relay_sc_t *sc, const relay_sc_node_t *v, size_t n,
                    uint32_t now_ms)
{
    size_t i;

    if (sc == NULL)
    {
        return;
    }
    (void)memset(sc, 0, sizeof(*sc));
    sc->active = true;
    sc->t0_ms  = now_ms;
    for (i = 0U; (v != NULL) && (i < n) && (sc->n < RELAY_MAX_NODES); i++)
    {
        if ((v[i].proto_ver == 0U) ||
            (v[i].proto_ver >= RELAY_SC_PROTO_SYNC))
        {
            sc->node_id[sc->n] = v[i].node_id;
            sc->answers[sc->n] = v[i].time_answers;
            sc->n++;
        }
    }
}

relay_sc_result_t relay_sc_step(relay_sc_t *sc, const relay_sc_node_t *v,
                                size_t n, uint32_t now_ms)
{
    const relay_sc_node_t *p;
    relay_sc_result_t      res = RELAY_SC_GO;
    bool                   missing = false;
    uint8_t                i;

    if ((sc == NULL) || !sc->active)
    {
        return RELAY_SC_REFUSE;
    }
    for (i = 0U; (i < sc->n) && (res == RELAY_SC_GO); i++)
    {
        p = (v != NULL) ? prv_sc_find(v, n, sc->node_id[i]) : NULL;
        if (p == NULL)
        {
            /* gone: not waited for */
        }
        else if (p->time_answers == sc->answers[i])
        {
            missing = true;
        }
        else if (p->sync_state != PROTO_SYNC_LOCKED)
        {
            res = RELAY_SC_REFUSE;
        }
        else
        {
            /* fresh and locked */
        }
    }
    if ((res == RELAY_SC_GO) && missing)
    {
        res = ((now_ms - sc->t0_ms) >= RELAY_SC_WAIT_MS) ? RELAY_SC_REFUSE :
                                                           RELAY_SC_WAIT;
    }
    if (res != RELAY_SC_WAIT)
    {
        sc->active = false;
    }
    return res;
}

/* ---- Start-all result (section 5.1, step R7) ------------------------- */

void relay_sr_begin(relay_sr_t *sr, uint8_t seq, uint32_t session_id,
                    int64_t start_at_us, const uint8_t *ids, size_t n,
                    uint32_t now_ms)
{
    size_t i;

    if (sr == NULL)
    {
        return;
    }
    (void)memset(sr, 0, sizeof(*sr));
    sr->active      = true;
    sr->seq         = seq;
    sr->session_id  = session_id;
    sr->start_at_us = start_at_us;
    sr->t0_ms       = now_ms;
    for (i = 0U; (ids != NULL) && (i < n) && (sr->n < RELAY_MAX_NODES); i++)
    {
        sr->node_id[sr->n] = ids[i];
        sr->status[sr->n]  = RELAY_SR_NO_ANSWER;
        sr->n++;
    }
}

bool relay_sr_note(relay_sr_t *sr, uint8_t node_id, uint8_t seq,
                   uint8_t status)
{
    uint8_t i;

    if ((sr == NULL) || !sr->active || (seq != sr->seq))
    {
        return false;
    }
    for (i = 0U; i < sr->n; i++)
    {
        if (sr->node_id[i] == node_id)
        {
            if (sr->status[i] == RELAY_SR_NO_ANSWER)
            {
                sr->status[i] = status;
            }
            return true;
        }
    }
    if (sr->n < RELAY_MAX_NODES)
    {
        sr->node_id[sr->n] = node_id;
        sr->status[sr->n]  = status;
        sr->n++;
    }
    return true;
}

bool relay_sr_complete(const relay_sr_t *sr, uint32_t now_ms)
{
    uint8_t i;
    bool    all = true;

    if ((sr == NULL) || !sr->active)
    {
        return false;
    }
    for (i = 0U; i < sr->n; i++)
    {
        if (sr->status[i] == RELAY_SR_NO_ANSWER)
        {
            all = false;
        }
    }
    return all || ((now_ms - sr->t0_ms) >= RELAY_SR_WAIT_MS);
}

uint8_t relay_sr_outcome(const relay_sr_t *sr)
{
    uint8_t i;
    uint8_t ok      = 0U;
    uint8_t refused = 0U;
    uint8_t missing = 0U;
    uint8_t out;

    if (sr == NULL)
    {
        return RELAY_SR_NONE;
    }
    for (i = 0U; i < sr->n; i++)
    {
        if (sr->status[i] == RELAY_SR_NO_ANSWER)
        {
            missing++;
        }
        else if (sr->status[i] == (uint8_t)PROTO_ST_OK)
        {
            ok++;
        }
        else
        {
            refused++;
        }
    }
    if (missing > 0U)
    {
        out = RELAY_SR_INCOMPLETE;
    }
    else if ((ok > 0U) && (refused > 0U))
    {
        out = RELAY_SR_SPLIT;
    }
    else if (ok > 0U)
    {
        out = RELAY_SR_ALL;
    }
    else
    {
        out = RELAY_SR_NONE;
    }
    return out;
}

uint16_t relay_pack_start_result(const relay_sr_t *sr, uint8_t *out)
{
    uint8_t i;
    size_t  o = 15U;

    if ((sr == NULL) || (out == NULL) || (sr->n > RELAY_MAX_NODES))
    {
        return 0U;
    }
    out[0] = sr->seq;
    le_put_u32(&out[1], sr->session_id);
    le_put_i64(&out[5], sr->start_at_us);
    out[13] = relay_sr_outcome(sr);
    out[14] = sr->n;
    for (i = 0U; i < sr->n; i++)
    {
        out[o]      = sr->node_id[i];
        out[o + 1U] = sr->status[i];
        o += 2U;
    }
    return (uint16_t)o;
}
