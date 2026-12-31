/**
 * @file    relay.c
 * @brief   USB relay between the host and the nodes (step R4,
 *          docs/relay_protocol.md).
 *
 * Host -> receiver (relay thread): COBS frames from the relay port are
 * decoded and parsed (relay_core.c). addr 0x00 is a receiver command;
 * 1-254 a node; 0xFF every ready node. Node requests are checked
 * (section 3), tracked in flight (4.1) and written unchanged to the node.
 * The receiver answers itself when the node cannot (NO_NODE, RELAY_FULL,
 * RELAY_REFUSED, DOWNLOAD_ACTIVE, NODE_LOST).
 *
 * Node -> host (Bluetooth RX thread, central.c hooks): every frame is sent
 * unchanged behind its node's addr. When USB is too slow, preview events
 * are dropped at once and counted (4.2); responses and bulk data wait for
 * room (4.4), which holds Bluetooth reception, and are dropped only after
 * 1 s (responses) or 5 s (bulk, the node's stall time).
 *
 * Receiver commands: R_GET_VERSION, R_GET_STATUS, R_REBOOT, R_ENTER_UF2
 * (R4); R_SCAN, R_GET_NODES, R_SET_NODES (R5); R_SET_TIME, R_GET_TIME
 * (R6, the clock in timesync.c; a sample's arrival is stamped in the USB
 * ISR); R_GET_BONDS, R_UNPAIR (R8, the receiver's bonds with the nodes).
 * A repeated (id, seq) of a state-changing command within 5 s is
 * answered again without running it (section 5).
 *
 * Downloads: the relay tells the central which node downloads (section
 * 4.4), so the other links get a longer interval and scanning pauses.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

#include <hal/nrf_power.h>

#include <app_version.h>

#include "central.h"
#include "proto_defs.h"
#include "proto_frame.h"
#include "relay.h"
#include "relay_core.h"
#include "relay_usb.h"
#include "sismo_le.h"
#include "timesync.h"

LOG_MODULE_REGISTER(relay, LOG_LEVEL_INF);

/* ---- Constants --------------------------------------------------------- */

#define RELAY_STACK_SIZE        (2048U)
#define RELAY_PRIORITY          (7)
/* The thread wakes at least this often to forget stale requests. */
#define RELAY_TICK_MS           (100)
#define RELAY_SC_TICK_MS        (10)
/* How long a frame may wait for room in the USB ring. */
#define RELAY_RSP_WAIT_MS       (1000)
#define RELAY_BULK_WAIT_MS      (PROTO_BULK_STALL_MS)
/* Time for a response to leave over USB before a reboot. */
#define RELAY_REBOOT_DELAY_MS   (200)
/* Adafruit nRF52 bootloader: GPREGRET value that starts UF2 mode
 * (DFU_MAGIC_UF2_RESET), as a double-tap on reset does (RP-6). */
#define RELAY_GPREGRET_UF2      (0x57U)
#define RELAY_ISR_CHUNK         (64U)
/* Receiver response payloads: R_GET_STATUS is the largest (R8). */
#define RELAY_PL_MAX            (RELAY_STATUS_MAX)
BUILD_ASSERT(RELAY_PL_MAX >= RELAY_BONDS_PAYLOAD_MAX, "R_GET_BONDS");
BUILD_ASSERT(RELAY_PL_MAX >= RELAY_GET_TIME_LEN, "R_GET_TIME");
BUILD_ASSERT(RELAY_REQ_MAX <= CENTRAL_SEND_MAX, "node request limit");
BUILD_ASSERT(RELAY_RX_BUF >= RELAY_WIRE_LEN(RELAY_ENV_IN_MAX), "input buffer");

/* ---- Types ------------------------------------------------------------- */

/** Buffers to build and encode one frame for the host. */
typedef struct
{
    uint8_t env[RELAY_ENV_OUT_MAX];
    uint8_t wire[RELAY_WIRE_LEN(RELAY_ENV_OUT_MAX)];
} relay_out_t;

/** Per-node event counters for R_GET_STATUS. */
typedef struct
{
    uint8_t  node_id;          /* 0: free */
    uint32_t forwarded;
    uint32_t dropped;
} relay_node_ctr_t;

/* ---- State ------------------------------------------------------------- */

static K_SEM_DEFINE(s_rx_sem, 0, 1);
static K_MUTEX_DEFINE(s_mtx);         /* s_track, s_dl, s_stats, s_ctr  */
static K_MUTEX_DEFINE(s_bt_out_mtx);  /* s_bt_out                       */

static relay_track_t    s_track;
static relay_dl_t       s_dl;
static relay_stats_t    s_stats;
static relay_node_ctr_t s_ctr[RELAY_MAX_NODES];
/* Event streams, each seq from 0 at boot (section 5.1), under s_mtx. */
static uint8_t          s_seq_node_state;
static uint8_t          s_seq_scan_result;
static uint8_t          s_dl_told;    /* download node the central knows */

/* Relay thread only: retry rule for state-changing receiver commands. */
static relay_dedup_t    s_dedup;

/* Relay thread only. */
static proto_cobs_rx_t  s_rx;
static uint8_t          s_rx_buf[RELAY_RX_BUF];
static uint8_t          s_env_in[RELAY_RX_BUF];
static relay_out_t      s_out;
static relay_status_t   s_status;

/* Bluetooth threads, under s_bt_out_mtx. */
static relay_out_t      s_bt_out;

K_THREAD_STACK_DEFINE(s_stack, RELAY_STACK_SIZE);
static struct k_thread  s_thread;

/* REC_START_ALL to 0xFF held during its check (RP-14, R7): relay thread
 * only. */
static relay_sc_t       s_sc;
static relay_env_t      s_sc_env;
static uint8_t          s_sc_frame[RELAY_REQ_MAX];
static int64_t          s_sc_at;      /* its start_at_us, 0 now        */

/* The answers to the last REC_START_ALL to 0xFF (R_START_RESULT, R7):
 * under s_mtx (answers come from the Bluetooth threads too). */
static relay_sr_t       s_sr;
static uint8_t          s_sr_last[RELAY_START_RESULT_MAX];
static uint16_t         s_sr_last_len;   /* 0: none since boot           */
static uint32_t         s_sr_last_ms;
static uint8_t          s_seq_start_result;

/* ---- Helpers ----------------------------------------------------------- */

static relay_node_ctr_t *prv_ctr(uint8_t node_id)
{
    relay_node_ctr_t *c = NULL;
    uint32_t          i;

    for (i = 0U; (i < RELAY_MAX_NODES) && (c == NULL); i++)
    {
        if (s_ctr[i].node_id == node_id)
        {
            c = &s_ctr[i];
        }
    }
    for (i = 0U; (i < RELAY_MAX_NODES) && (c == NULL); i++)
    {
        if (s_ctr[i].node_id == 0U)
        {
            c = &s_ctr[i];
            c->node_id = node_id;
        }
    }
    return c;   /* NULL if more nodes than slots: not counted */
}

/* Encode out->env (env_len bytes) and queue it for the host. */
static int32_t prv_send(relay_out_t *out, size_t env_len,
                        k_timeout_t timeout)
{
    size_t  wlen = 0U;
    int32_t rc   = relay_env_encode(out->env, env_len, out->wire,
                                    sizeof(out->wire), &wlen);

    if (rc == 0)
    {
        rc = relay_usb_send(out->wire, wlen, timeout);
    }
    return rc;
}

/* A response made by the receiver: to the host, with the given addr. */
static void prv_answer(relay_out_t *out, uint8_t addr, uint8_t id,
                       uint8_t seq, uint8_t status, const uint8_t *payload,
                       uint16_t payload_len)
{
    size_t  elen = 0U;
    int32_t rc   = relay_env_response(addr, id, seq, status, payload,
                                      payload_len, out->env,
                                      sizeof(out->env), &elen);

    if (rc == 0)
    {
        rc = prv_send(out, elen, K_MSEC(RELAY_RSP_WAIT_MS));
    }
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    if (rc == 0)
    {
        s_stats.relay_answers++;
    }
    else
    {
        s_stats.responses_dropped++;
    }
    if ((id == (uint8_t)PROTO_CMD_REC_START_ALL) &&
        (addr != RELAY_ADDR_RECEIVER) && (addr != RELAY_ADDR_ALL))
    {
        (void)relay_sr_note(&s_sr, addr, seq, status);
    }
    (void)k_mutex_unlock(&s_mtx);
    if (rc != 0)
    {
        LOG_WRN("answer to addr %u id 0x%02x dropped (%d)",
                (unsigned int)addr, (unsigned int)id, (int)rc);
    }
}

/* Tell the central when the downloading node changes (section 4.4). */
static void prv_dl_sync(void)
{
    uint8_t now_node;
    bool    changed;

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    now_node  = s_dl.node_id;
    changed   = (now_node != s_dl_told);
    s_dl_told = now_node;
    (void)k_mutex_unlock(&s_mtx);
    if (changed)
    {
        central_set_download(now_node);
    }
}

/* ---- Receiver commands (addr 0x00, section 5) -------------------------- */

static uint16_t prv_build_status(uint8_t *out, size_t cap)
{
    central_link_info_t li[RELAY_MAX_NODES];
    nt_dup_t            dups[RELAY_MAX_DUPS];
    pp_refused_t        ref[RELAY_MAX_REFUSED];
    relay_node_entry_t *n;
    relay_node_ctr_t   *c;
    size_t              count = central_links(li, RELAY_MAX_NODES);
    size_t              ndup  = central_dups(dups, RELAY_MAX_DUPS);
    size_t              nref  = central_refused(ref, RELAY_MAX_REFUSED);
    size_t              i;

    (void)memset(&s_status, 0, sizeof(s_status));
    s_status.clock_state = ts_clock_state();
    s_status.scanning    = central_scanning() ? 1U : 0U;
    s_status.count       = (uint8_t)count;
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    for (i = 0U; i < count; i++)
    {
        n = &s_status.node[i];
        n->slot            = li[i].slot;
        n->node_id         = li[i].node_id;
        n->wheel           = li[i].wheel;
        n->link_state      = li[i].link_state;
        (void)memcpy(n->bt_addr, li[i].bt_addr, sizeof(n->bt_addr));
        n->bt_addr_type    = li[i].bt_addr_type;
        n->rssi_dbm        = li[i].rssi_dbm;
        n->interval_1250us = li[i].interval_1250us;
        n->phy             = li[i].phy;
        n->att_mtu         = li[i].att_mtu;
        n->sync_state      = li[i].sync_state;
        n->security        = li[i].security;
        c = prv_ctr(li[i].node_id);
        if (c != NULL)
        {
            n->events_forwarded = c->forwarded;
            n->events_dropped   = c->dropped;
        }
    }
    if (s_sr_last_len > 0U)
    {
        le_put_u32(&s_status.last[0], k_uptime_get_32() - s_sr_last_ms);
        (void)memcpy(&s_status.last[4], s_sr_last, s_sr_last_len);
        s_status.last_len = (uint8_t)(4U + s_sr_last_len);
    }
    (void)k_mutex_unlock(&s_mtx);
    s_status.dup_count = (uint8_t)ndup;
    for (i = 0U; i < ndup; i++)
    {
        s_status.dup[i].node_id      = dups[i].node_id;
        (void)memcpy(s_status.dup[i].bt_addr, dups[i].addr, 6U);
        s_status.dup[i].bt_addr_type = dups[i].addr_type;
    }
    s_status.refused_count = (uint8_t)nref;
    for (i = 0U; i < nref; i++)
    {
        s_status.refused[i].node_id      = ref[i].node_id;
        (void)memcpy(s_status.refused[i].bt_addr, ref[i].addr, 6U);
        s_status.refused[i].bt_addr_type = ref[i].addr_type;
        s_status.refused[i].pair_error   = ref[i].pair_error;
    }
    return relay_pack_status(&s_status, out, cap);
}

/* R_GET_NODES payload: u8 count, then the IDs. */
static uint16_t prv_build_nodes(uint8_t *out, size_t cap)
{
    nt_list_t l;

    central_get_nodes(&l);
    return (uint16_t)nt_list_store(&l, out, cap);
}

/* R_GET_BONDS payload (R8). */
static uint16_t prv_build_bonds(uint8_t *out)
{
    central_bond_t cb[RELAY_BONDS_MAX];
    relay_bond_t   rb[RELAY_BONDS_MAX];
    size_t         n = central_bonds(cb, ARRAY_SIZE(cb));
    size_t         i;

    for (i = 0U; i < n; i++)
    {
        (void)memcpy(rb[i].bt_addr, cb[i].bt_addr, 6U);
        rb[i].bt_addr_type = cb[i].bt_addr_type;
        rb[i].node_id      = cb[i].node_id;
    }
    return relay_pack_bonds(rb, n, out);
}

/* R_UNPAIR (R8): run, fill u8 left, return the status. */
static uint8_t prv_unpair(const relay_env_t *e, uint8_t *pl, uint16_t *plen)
{
    uint8_t addr[6];
    uint8_t type = 0U;
    uint8_t left = 0U;
    uint8_t st;
    int32_t rc;

    *plen = 0U;
    st = relay_parse_unpair(e->payload, e->payload_len, addr, &type);
    if (st != 0U)
    {
        return st;
    }
    rc = central_unpair(addr, type, &left);
    if (rc == -ENOENT)
    {
        return (uint8_t)PROTO_ST_NOT_FOUND;
    }
    if (rc != 0)
    {
        return (uint8_t)PROTO_ST_FLASH_ERROR;   /* bond not deleted */
    }
    pl[0] = left;
    *plen = 1U;
    return (uint8_t)PROTO_ST_OK;
}

/* R_SCAN and R_SET_NODES: run, and return the status to answer. */
static uint8_t prv_state_cmd(const relay_env_t *e)
{
    const uint8_t *ids   = NULL;
    uint8_t        count = 0U;
    uint16_t       secs  = 0U;
    uint8_t        st;
    int32_t        rc;

    if (e->id == RELAY_CMD_R_SCAN)
    {
        st = relay_parse_scan(e->payload, e->payload_len, &secs);
        if (st == 0U)
        {
            central_scan(secs);
        }
        return st;
    }
    st = relay_parse_set_nodes(e->payload, e->payload_len, &ids, &count);
    if (st != 0U)
    {
        return st;
    }
    rc = central_set_nodes(ids, count);
    if (rc == -EINVAL)
    {
        st = (uint8_t)PROTO_ST_BAD_PARAM;     /* ID 0 or 255, or twice */
    }
    else if (rc != 0)
    {
        st = (uint8_t)PROTO_ST_FLASH_ERROR;   /* settings not saved */
    }
    else
    {
        st = (uint8_t)PROTO_ST_OK;
    }
    return st;
}

/* R_SET_TIME: run, fill the response payload, return the status. */
static uint8_t prv_set_time(const relay_env_t *e, bool have_t, int64_t t_arr,
                            uint8_t *pl, uint16_t *plen)
{
    relay_set_time_t req;
    rc_set_rsp_t     rsp;
    rc_result_t      r;
    uint8_t          st;

    *plen = 0U;
    st = relay_parse_set_time(e->payload, e->payload_len, &req);
    if (st != 0U)
    {
        return st;
    }
    if (!have_t)
    {
        /* Stamp lost (should not happen): no arrival time, no sample. */
        LOG_WRN("R_SET_TIME without an arrival stamp: refused");
        return (uint8_t)PROTO_ST_INTERNAL;
    }
    r = ts_set_time(t_arr, req.utc_us, req.mode, &req.q, &rsp);
    switch (r)
    {
        case RC_OK:
            st    = (uint8_t)PROTO_ST_OK;
            *plen = relay_pack_set_time(&rsp, pl);
            break;
        case RC_E_RECORDING:
            st = (uint8_t)PROTO_ST_RECORDING;
            break;
        case RC_E_GPS_NOT_READY:
            st = RELAY_ST_GPS_NOT_READY;
            break;
        default:
            st = (uint8_t)PROTO_ST_BAD_PARAM;   /* unknown mode */
            break;
    }
    return st;
}

static void prv_reboot(bool uf2)
{
    /* Let the response leave before the USB device goes away. */
    k_msleep(RELAY_REBOOT_DELAY_MS);
    central_stop();
    if (uf2)
    {
        nrf_power_gpregret_set(NRF_POWER, 0U, RELAY_GPREGRET_UF2);
    }
    sys_reboot(SYS_REBOOT_COLD);
}

static void prv_receiver_cmd(const relay_env_t *e, bool have_t,
                             int64_t t_arr)
{
    static const relay_version_t ver = {
        (uint8_t)APP_VERSION_MAJOR, (uint8_t)APP_VERSION_MINOR,
        (uint8_t)APP_PATCHLEVEL, STRINGIFY(APP_EXTRAVERSION),
        STRINGIFY(APP_BUILD_VERSION)
    };
    uint8_t  pl[RELAY_PL_MAX];
    uint16_t plen   = 0U;
    uint8_t  st     = (uint8_t)PROTO_ST_OK;
    uint32_t now    = k_uptime_get_32();
    bool     reboot = false;
    bool     uf2    = false;

    switch (e->id)
    {
        case RELAY_CMD_R_SCAN:
        case RELAY_CMD_R_SET_NODES:
            /* State-changing: a retry is answered, not run again. */
            if (!relay_dedup_check(&s_dedup, e->id, e->seq, now, &st))
            {
                st = prv_state_cmd(e);
                relay_dedup_store(&s_dedup, e->id, e->seq, st, now);
            }
            break;
        case RELAY_CMD_R_GET_NODES:
            if (e->payload_len != 0U)
            {
                st = (uint8_t)PROTO_ST_BAD_LENGTH;
            }
            else
            {
                plen = prv_build_nodes(pl, sizeof(pl));
            }
            break;
        case RELAY_CMD_R_GET_VERSION:
        case RELAY_CMD_R_GET_STATUS:
        case RELAY_CMD_R_REBOOT:
        case RELAY_CMD_R_ENTER_UF2:
            if (e->payload_len != 0U)
            {
                st = (uint8_t)PROTO_ST_BAD_LENGTH;
            }
            else if (e->id == RELAY_CMD_R_GET_VERSION)
            {
                plen = relay_pack_version(&ver, pl);
            }
            else if (e->id == RELAY_CMD_R_GET_STATUS)
            {
                plen = prv_build_status(pl, sizeof(pl));
                if (plen == 0U)
                {
                    st = (uint8_t)PROTO_ST_INTERNAL;
                }
            }
            else
            {
                reboot = true;
                uf2    = (e->id == RELAY_CMD_R_ENTER_UF2);
            }
            break;
        case RELAY_CMD_R_SET_TIME:
            /* State-changing: a retry gets the stored response. */
            if (relay_dedup_check(&s_dedup, e->id, e->seq, now, &st))
            {
                const uint8_t *sp = relay_dedup_payload(&s_dedup, &plen);

                (void)memcpy(pl, sp, plen);
            }
            else
            {
                st = prv_set_time(e, have_t, t_arr, pl, &plen);
                relay_dedup_store(&s_dedup, e->id, e->seq, st, now);
                relay_dedup_store_payload(&s_dedup, pl, plen);
            }
            break;
        case RELAY_CMD_R_UNPAIR:
            /* State-changing: a retry gets the stored response. */
            if (relay_dedup_check(&s_dedup, e->id, e->seq, now, &st))
            {
                const uint8_t *sp = relay_dedup_payload(&s_dedup, &plen);

                (void)memcpy(pl, sp, plen);
            }
            else
            {
                st = prv_unpair(e, pl, &plen);
                relay_dedup_store(&s_dedup, e->id, e->seq, st, now);
                relay_dedup_store_payload(&s_dedup, pl, plen);
            }
            break;
        case RELAY_CMD_R_GET_BONDS:
            if (e->payload_len != 0U)
            {
                st = (uint8_t)PROTO_ST_BAD_LENGTH;
            }
            else
            {
                plen = prv_build_bonds(pl);
            }
            break;
        case RELAY_CMD_R_GET_TIME:
            if (e->payload_len != 0U)
            {
                st = (uint8_t)PROTO_ST_BAD_LENGTH;
            }
            else
            {
                rc_info_t info;

                ts_get_info(&info);
                plen = relay_pack_get_time(&info, pl);
            }
            break;
        default:
            st = (uint8_t)PROTO_ST_UNKNOWN_CMD;
            break;
    }
    prv_answer(&s_out, RELAY_ADDR_RECEIVER, e->id, e->seq, st, pl, plen);
    if (reboot)
    {
        LOG_WRN("host asked for %s: rebooting",
                uf2 ? "the UF2 bootloader" : "a reboot");
        prv_reboot(uf2);
    }
}

/* ---- Host -> node ------------------------------------------------------ */

/* Forward one request to one node. @return 0, or the status to answer. */
static uint8_t prv_forward(uint8_t node_id, const relay_env_t *e)
{
    bool     is_read = (e->id == (uint8_t)PROTO_CMD_SESS_READ);
    uint32_t now     = k_uptime_get_32();
    uint8_t  st      = 0U;
    int32_t  rc;

    if (!central_is_ready(node_id))
    {
        return RELAY_ST_NO_NODE;
    }
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    if (is_read)
    {
        st = relay_dl_check(&s_dl, node_id);
    }
    if ((st == 0U) &&
        (relay_track_add(&s_track, node_id, e->id, e->seq, now) != 0))
    {
        st = RELAY_ST_RELAY_FULL;
    }
    if ((st == 0U) && is_read)
    {
        relay_dl_begin(&s_dl, node_id, now);
    }
    (void)k_mutex_unlock(&s_mtx);
    if (st != 0U)
    {
        return st;
    }

    rc = central_send(node_id, e->frame, e->frame_len);
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    if (rc == 0)
    {
        s_stats.to_node++;
    }
    else
    {
        (void)relay_track_take(&s_track, node_id, e->id, e->seq);
        if (is_read)
        {
            relay_dl_end(&s_dl, node_id);
        }
    }
    (void)k_mutex_unlock(&s_mtx);
    if (rc == 0)
    {
        st = 0U;
    }
    else if (rc == -ENOENT)
    {
        st = RELAY_ST_NO_NODE;
    }
    else if (rc == -EMSGSIZE)
    {
        /* Longer than this link's ATT MTU allows (a smaller MTU than 498). */
        LOG_WRN("node %u: request of %u bytes over the link's MTU",
                (unsigned int)node_id, (unsigned int)e->frame_len);
        st = RELAY_ST_REFUSED;
    }
    else
    {
        /* -EBUSY: same (id, seq) as the receiver's own request; or no
         * Bluetooth buffer. The host retries after its timeout. */
        LOG_WRN("node %u: request id 0x%02x not sent (%d)",
                (unsigned int)node_id, (unsigned int)e->id, (int)rc);
        st = RELAY_ST_RELAY_FULL;
    }
    if (is_read)
    {
        prv_dl_sync();
    }
    return st;
}

/* Every ready node, in turn; each answers with its own addr. */
static void prv_fan_out(const relay_env_t *e)
{
    uint8_t ids[RELAY_MAX_NODES];
    size_t  n;
    size_t  i;
    uint8_t st;

    n = central_ready_nodes(ids, ARRAY_SIZE(ids));
    if (n == 0U)
    {
        prv_answer(&s_out, RELAY_ADDR_ALL, e->id, e->seq, RELAY_ST_NO_NODE,
                   NULL, 0U);
    }
    for (i = 0U; i < n; i++)
    {
        st = prv_forward(ids[i], e);
        if (st != 0U)
        {
            prv_answer(&s_out, ids[i], e->id, e->seq, st, NULL, 0U);
        }
    }
}

/* One answer per ready node, nothing sent to any (section 4.3). */
static void prv_answer_each(const relay_env_t *e, uint8_t status)
{
    uint8_t ids[RELAY_MAX_NODES];
    size_t  n;
    size_t  i;

    n = central_ready_nodes(ids, ARRAY_SIZE(ids));
    if (n == 0U)
    {
        prv_answer(&s_out, RELAY_ADDR_ALL, e->id, e->seq, RELAY_ST_NO_NODE,
                   NULL, 0U);
    }
    for (i = 0U; i < n; i++)
    {
        prv_answer(&s_out, ids[i], e->id, e->seq, status, NULL, 0U);
    }
}

static size_t prv_sc_view(relay_sc_node_t *v, size_t cap)
{
    central_time_t t[RELAY_MAX_NODES];
    size_t         n;
    size_t         i;

    n = central_time_view(t, MIN(cap, ARRAY_SIZE(t)));
    for (i = 0U; i < n; i++)
    {
        v[i].node_id      = t[i].node_id;
        v[i].sync_state   = t[i].sync_state;
        v[i].proto_ver    = t[i].proto_ver;
        v[i].time_answers = t[i].time_answers;
    }
    return n;
}

/* Every node answered the start-all, or 2 s passed: R_START_RESULT to the
 * host, kept for R_GET_STATUS (section 5.1, R7). */
static void prv_sr_poll(uint32_t now)
{
    uint8_t  pl[RELAY_START_RESULT_MAX];
    uint16_t plen = 0U;
    uint8_t  seq  = 0U;
    uint8_t  outcome = RELAY_SR_NONE;
    bool     done;

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    done = relay_sr_complete(&s_sr, now);
    if (done)
    {
        s_sr.active = false;
        plen    = relay_pack_start_result(&s_sr, pl);
        outcome = relay_sr_outcome(&s_sr);
        (void)memcpy(s_sr_last, pl, plen);
        s_sr_last_len = plen;
        s_sr_last_ms  = now;
        seq = s_seq_start_result;
        s_seq_start_result++;
    }
    (void)k_mutex_unlock(&s_mtx);
    if (!done)
    {
        return;
    }
    if (outcome == RELAY_SR_ALL)
    {
        LOG_INF("start all: every node started (%u)",
                (unsigned int)pl[14]);
    }
    else
    {
        LOG_WRN("start all: outcome %u (1 none, 2 split, 3 incomplete), "
                "%u nodes", (unsigned int)outcome, (unsigned int)pl[14]);
    }
    prv_answer(&s_out, RELAY_ADDR_RECEIVER, RELAY_EVT_R_START_RESULT, seq,
               (uint8_t)PROTO_ST_OK, pl, plen);
}

/* The check's result, from the relay thread's loop (RP-14). */
static void prv_sc_poll(uint32_t now)
{
    relay_sc_node_t   v[RELAY_MAX_NODES];
    relay_sc_result_t res;
    rc_info_t         ti;
    size_t            n;
    size_t            i;

    if (!s_sc.active)
    {
        return;
    }
    n   = prv_sc_view(v, ARRAY_SIZE(v));
    res = relay_sc_step(&s_sc, v, n, now);
    if (res == RELAY_SC_GO)
    {
        /* The check took time: the lead again, so the start goes out to
         * all with room to spare or to none. */
        (void)memset(&ti, 0, sizeof(ti));
        ts_get_info(&ti);
        if ((ti.clock_state != RC_ST_NOT_SET) &&
            relay_start_too_late(s_sc_at, ti.now_us))
        {
            LOG_WRN("start all refused after the check: start_at %lld us "
                    "ahead, under %lld", (long long)(s_sc_at - ti.now_us),
                    (long long)RELAY_START_LATE_US);
            prv_answer_each(&s_sc_env, (uint8_t)PROTO_ST_BAD_PARAM);
            return;
        }
        LOG_INF("start all: %u nodes locked, checked in %u ms",
                (unsigned int)n, (unsigned int)(now - s_sc.t0_ms));
        prv_fan_out(&s_sc_env);
    }
    else if (res == RELAY_SC_REFUSE)
    {
        for (i = 0U; i < n; i++)
        {
            LOG_WRN("start all refused: node %u sync_state %u",
                    (unsigned int)v[i].node_id, (unsigned int)v[i].sync_state);
        }
        prv_answer_each(&s_sc_env, RELAY_ST_NOT_ALL_SYNCED);
    }
    else
    {
        /* waiting for a fresh GET_TIME */
    }
}

/*
 * REC_START_ALL to 0xFF (section 4.3, RP-14, step R7): a future start too
 * close to the receiver clock is refused (BAD_PARAM for each node); unless
 * allow_unsynced, every ready node must be locked by a fresh GET_TIME, or
 * none is started (NOT_ALL_SYNCED for each).
 */
static void prv_start_all(const relay_env_t *e)
{
    relay_sc_node_t v[RELAY_MAX_NODES];
    uint8_t         ids[RELAY_MAX_NODES];
    rc_info_t       ti;
    int64_t         at = 0;
    uint8_t         flags = 0U;
    size_t          n;
    bool            busy;
    bool            parsed;

    /* One start-all at a time: until every node answered (R_START_RESULT)
     * another is answered RELAY_FULL, with no result of its own. */
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    busy = s_sr.active || s_sc.active;
    (void)k_mutex_unlock(&s_mtx);
    if (busy)
    {
        prv_answer(&s_out, RELAY_ADDR_ALL, e->id, e->seq, RELAY_ST_RELAY_FULL,
                   NULL, 0U);
        return;
    }
    parsed = relay_start_all_parse(e->payload, e->payload_len, &flags, &at);
    n = central_ready_nodes(ids, ARRAY_SIZE(ids));
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    relay_sr_begin(&s_sr, e->seq,
                   (e->payload_len >= 4U) ? le_get_u32(e->payload) : 0U,
                   at, ids, n, k_uptime_get_32());
    (void)k_mutex_unlock(&s_mtx);
    if (!parsed)
    {
        prv_fan_out(e);   /* each node answers BAD_LENGTH */
        return;
    }
    (void)memset(&ti, 0, sizeof(ti));
    ts_get_info(&ti);
    /* Without the receiver clock no start time can be checked, and a
     * node may still hold a lock from before (R7): refused, except a
     * start now that the user allowed unsynced (RP-12). */
    if ((ti.clock_state == RC_ST_NOT_SET) &&
        ((at != 0) || ((flags & (uint8_t)PROTO_START_ALLOW_UNSYNCED) == 0U)))
    {
        LOG_WRN("start all refused: receiver clock not set");
        prv_answer_each(e, RELAY_ST_NO_CLOCK);
        return;
    }
    if (relay_start_too_soon(at, ti.now_us))
    {
        LOG_WRN("start all refused: start_at %lld us ahead, under %lld",
                (long long)(at - ti.now_us), (long long)RELAY_START_MARGIN_US);
        prv_answer_each(e, (uint8_t)PROTO_ST_BAD_PARAM);
        return;
    }
    if ((flags & (uint8_t)PROTO_START_ALLOW_UNSYNCED) != 0U)
    {
        prv_fan_out(e);   /* the user confirmed an unsynced start */
        return;
    }
    n = prv_sc_view(v, ARRAY_SIZE(v));
    if (n == 0U)
    {
        prv_answer(&s_out, RELAY_ADDR_ALL, e->id, e->seq, RELAY_ST_NO_NODE,
                   NULL, 0U);
        return;
    }
    /* Keep the frame: s_env_in takes the next host frame. */
    (void)memcpy(s_sc_frame, e->frame, e->frame_len);
    s_sc_env         = *e;
    s_sc_env.frame   = s_sc_frame;
    s_sc_env.payload = &s_sc_frame[e->payload - e->frame];
    s_sc_at = at;
    relay_sc_begin(&s_sc, v, n, k_uptime_get_32());
    central_time_refresh();
    prv_sc_poll(k_uptime_get_32());
}

static void prv_to_nodes(const relay_env_t *e)
{
    uint8_t st = relay_check_node_request(e);

    if (st != 0U)
    {
        prv_answer(&s_out, e->addr, e->id, e->seq, st, NULL, 0U);
        return;
    }
    if (e->addr != RELAY_ADDR_ALL)
    {
        st = prv_forward(e->addr, e);
        if (st != 0U)
        {
            prv_answer(&s_out, e->addr, e->id, e->seq, st, NULL, 0U);
        }
        return;
    }
    if (e->id == (uint8_t)PROTO_CMD_REC_START_ALL)
    {
        prv_start_all(e);
        return;
    }
    prv_fan_out(e);
}

static void prv_on_wire(const uint8_t *enc, size_t enc_len, bool have_t,
                        int64_t t_arr)
{
    relay_env_t e;
    size_t      len = 0U;
    bool        ok;

    ok = (proto_cobs_decode(enc, enc_len, s_env_in, sizeof(s_env_in),
                            &len) == PROTO_FRAME_OK) &&
         (relay_env_parse(s_env_in, len, &e) == 0);
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    if (ok)
    {
        s_stats.host_frames++;
    }
    else
    {
        s_stats.host_bad++;
    }
    (void)k_mutex_unlock(&s_mtx);
    if (!ok)
    {
        return;   /* dropped without a reply (section 2) */
    }
    if (e.addr == RELAY_ADDR_RECEIVER)
    {
        prv_receiver_cmd(&e, have_t, t_arr);
    }
    else
    {
        prv_to_nodes(&e);
    }
}

static void prv_thread(void *p1, void *p2, void *p3)
{
    uint8_t  chunk[RELAY_ISR_CHUNK];
    size_t   n;
    size_t   i;
    size_t   flen   = 0U;
    int64_t  t_arr  = 0;
    bool     have_t = false;
    uint32_t now;

    (void)p1;
    (void)p2;
    (void)p3;
    proto_cobs_rx_init(&s_rx, s_rx_buf, sizeof(s_rx_buf));
    for (;;)
    {
        /* 10 ms while a REC_START_ALL check runs or its answers come
         * in (RP-14, R_START_RESULT). */
        (void)k_sem_take(&s_rx_sem,
                         K_MSEC((s_sc.active || s_sr.active) ?
                                RELAY_SC_TICK_MS : RELAY_TICK_MS));
        prv_sc_poll(k_uptime_get_32());
        prv_sr_poll(k_uptime_get_32());
        n = relay_usb_read(chunk, sizeof(chunk));
        while (n > 0U)
        {
            for (i = 0U; i < n; i++)
            {
                if (chunk[i] == 0U)
                {
                    /* Arrival of the frame this 0x00 ends (R_SET_TIME). */
                    have_t = relay_usb_zero_stamp(&t_arr);
                }
                if (proto_cobs_rx_feed(&s_rx, chunk[i], &flen))
                {
                    prv_on_wire(s_rx_buf, flen, have_t, t_arr);
                }
            }
            n = relay_usb_read(chunk, sizeof(chunk));
        }
        now = k_uptime_get_32();
        (void)k_mutex_lock(&s_mtx, K_FOREVER);
        (void)relay_track_expire(&s_track, now);
        if (relay_dl_expire(&s_dl, now))
        {
            LOG_INF("download ended: no chunk for %u ms",
                    (unsigned int)RELAY_INFLIGHT_MS);
        }
        (void)k_mutex_unlock(&s_mtx);
        prv_dl_sync();
    }
}

/* ---- Node -> host (central.c hooks, Bluetooth threads) ----------------- */

static void prv_node_frame(uint8_t node_id, central_ch_t ch,
                           const uint8_t *data, uint16_t len)
{
    relay_node_ctr_t *c;
    k_timeout_t       wait;
    uint32_t          now = k_uptime_get_32();
    uint8_t           id;
    int32_t           rc;

    if ((data == NULL) || (len < PROTO_RSP_OVERHEAD) ||
        (len > RELAY_FRAME_OUT_MAX))
    {
        return;
    }
    id = data[2];

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    if (ch == CENTRAL_CH_RESPONSE)
    {
        (void)relay_track_take(&s_track, node_id, id, data[3]);
        if (id == (uint8_t)PROTO_CMD_REC_START_ALL)
        {
            (void)relay_sr_note(&s_sr, node_id, data[3], data[4]);
        }
        if (id == (uint8_t)PROTO_CMD_SESS_READ)
        {
            relay_dl_response(&s_dl, node_id, data[4], now);
        }
    }
    else if (ch == CENTRAL_CH_BULK)
    {
        if (id == (uint8_t)PROTO_EVT_BULK_END)
        {
            relay_dl_end(&s_dl, node_id);
        }
        else
        {
            relay_dl_chunk(&s_dl, node_id, now);
        }
    }
    else
    {
        /* preview: nothing to track */
    }
    (void)k_mutex_unlock(&s_mtx);
    if (ch != CENTRAL_CH_PREVIEW)
    {
        prv_dl_sync();
    }

    if (ch == CENTRAL_CH_PREVIEW)
    {
        wait = K_NO_WAIT;
    }
    else if (ch == CENTRAL_CH_BULK)
    {
        wait = K_MSEC(RELAY_BULK_WAIT_MS);
    }
    else
    {
        wait = K_MSEC(RELAY_RSP_WAIT_MS);
    }

    (void)k_mutex_lock(&s_bt_out_mtx, K_FOREVER);
    s_bt_out.env[0] = node_id;
    (void)memcpy(&s_bt_out.env[1], data, len);
    rc = prv_send(&s_bt_out, (size_t)len + 1U, wait);
    (void)k_mutex_unlock(&s_bt_out_mtx);

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    c = prv_ctr(node_id);
    if (ch == CENTRAL_CH_RESPONSE)
    {
        if (rc != 0)
        {
            s_stats.responses_dropped++;
        }
    }
    else if (rc == 0)
    {
        s_stats.events_forwarded++;
        if (c != NULL)
        {
            c->forwarded++;
        }
    }
    else
    {
        if (ch == CENTRAL_CH_PREVIEW)
        {
            s_stats.preview_dropped++;
        }
        else
        {
            s_stats.bulk_dropped++;
        }
        if (c != NULL)
        {
            c->dropped++;
        }
    }
    (void)k_mutex_unlock(&s_mtx);
}

static void prv_node_link(uint8_t node_id, uint8_t slot, bool ready,
                          uint8_t reason, uint8_t wheel, uint8_t sync_state,
                          uint8_t security, uint8_t pair_error)
{
    relay_track_entry_t lost;
    uint8_t             pl[RELAY_NODE_STATE_LEN];
    uint16_t            plen;
    uint8_t             seq;
    bool                more = true;

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    seq = s_seq_node_state;
    s_seq_node_state++;
    if (!ready)
    {
        relay_dl_end(&s_dl, node_id);
    }
    (void)k_mutex_unlock(&s_mtx);
    prv_dl_sync();

    (void)k_mutex_lock(&s_bt_out_mtx, K_FOREVER);
    plen = relay_pack_node_state(node_id, slot,
                                 ready ? CENTRAL_LS_READY : 0U,
                                 ready ? 0U : reason, wheel, sync_state,
                                 security, pair_error, pl);
    prv_answer(&s_bt_out, RELAY_ADDR_RECEIVER, RELAY_EVT_R_NODE_STATE, seq,
               (uint8_t)PROTO_ST_OK, pl, plen);
    /* Every host request still in flight to that node: NODE_LOST now,
     * instead of the host's timeout (section 4.1). */
    while (more && !ready)
    {
        (void)k_mutex_lock(&s_mtx, K_FOREVER);
        more = relay_track_pop_node(&s_track, node_id, &lost);
        (void)k_mutex_unlock(&s_mtx);
        if (more)
        {
            prv_answer(&s_bt_out, node_id, lost.id, lost.seq,
                       RELAY_ST_NODE_LOST, NULL, 0U);
        }
    }
    (void)k_mutex_unlock(&s_bt_out_mtx);
}

static void prv_scan_result(const central_scan_result_t *r)
{
    uint8_t  pl[RELAY_SCAN_RESULT_LEN];
    uint16_t plen;
    uint8_t  seq;

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    seq = s_seq_scan_result;
    s_seq_scan_result++;
    (void)k_mutex_unlock(&s_mtx);

    plen = relay_pack_scan_result(r->bt_addr, r->bt_addr_type, r->rssi_dbm,
                                  r->node_id, r->flags, r->name,
                                  r->name_len, pl);
    (void)k_mutex_lock(&s_bt_out_mtx, K_FOREVER);
    prv_answer(&s_bt_out, RELAY_ADDR_RECEIVER, RELAY_EVT_R_SCAN_RESULT, seq,
               (uint8_t)PROTO_ST_OK, pl, plen);
    (void)k_mutex_unlock(&s_bt_out_mtx);
}

static bool prv_seq_busy(uint8_t node_id, uint8_t id, uint8_t seq)
{
    bool busy;

    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    busy = relay_track_has(&s_track, node_id, id, seq);
    (void)k_mutex_unlock(&s_mtx);
    return busy;
}

static const central_cb_t s_central_cb = {
    .frame       = prv_node_frame,
    .link        = prv_node_link,
    .seq_busy    = prv_seq_busy,
    .scan_result = prv_scan_result,
};

/* ---- Public API -------------------------------------------------------- */

int32_t relay_init(void)
{
    int32_t rc;

    relay_track_init(&s_track);
    relay_dl_init(&s_dl);
    rc = relay_usb_init(&s_rx_sem);
    if (rc != 0)
    {
        return rc;
    }
    (void)k_thread_create(&s_thread, s_stack, K_THREAD_STACK_SIZEOF(s_stack),
                          prv_thread, NULL, NULL, NULL,
                          K_PRIO_PREEMPT(RELAY_PRIORITY), 0, K_NO_WAIT);
    (void)k_thread_name_set(&s_thread, "relay");
    return 0;
}

const central_cb_t *relay_central_cb(void)
{
    return &s_central_cb;
}

void relay_get_stats(relay_stats_t *stats)
{
    if (stats == NULL)
    {
        return;
    }
    (void)k_mutex_lock(&s_mtx, K_FOREVER);
    *stats = s_stats;
    (void)k_mutex_unlock(&s_mtx);
}
