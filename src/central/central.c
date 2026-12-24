/**
 * @file    central.c
 * @brief   BLE central of the SISMO nodes (step R3: one node; step R4:
 *          frames to and from the relay).
 *
 * Flow per link:
 *   scan (passive) -> a "SISMO-<id>" advertiser, id 1-254 -> connect
 *   -> ATT MTU exchange and data length 251 requested (2M PHY: the node
 *      asks for it; the receiver asks only if the ready link is not on it)
 *   -> discover the SISMO service (NCS GATT discovery manager)
 *   -> subscribe to Response, Preview and Bulk -> ready -> GET_VERSION.
 * A link loss frees the connection object; scanning restarts from the
 * "recycled" callback, so the node is reconnected on its own.
 *
 * The node puts its name in the advertising data and the service UUID in
 * the scan response (SISMO_node protocol.md 3.2). The scan is passive and
 * selects nodes by name; the service is confirmed by discovery, and a
 * device without it is disconnected.
 *
 * Relay (R4): every node frame but the answers to the receiver's own
 * GET_VERSION goes to the relay's frame hook; central_send() writes host
 * requests to the node. The receiver's own seq avoids the host's requests
 * in flight (relay_protocol.md 4.1).
 *
 * Threads: scan, connection and GATT callbacks run in the Bluetooth host
 * threads; GET_VERSION and scan restarts run on the system workqueue;
 * central_send() and the queries run in the relay thread. s_lock guards the
 * link's connection pointer, version state and stats.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <bluetooth/gatt_dm.h>

#include "central.h"
#include "node_name.h"
#include "node_version.h"
#include "proto_defs.h"
#include "proto_frame.h"

LOG_MODULE_REGISTER(central, LOG_LEVEL_INF);

/* ---- Constants --------------------------------------------------------- */

#define CENTRAL_UUID(n) \
    BT_UUID_128_ENCODE(0x60160000U + (n), 0x02faU, 0x4f83U, 0x9fdeU, \
                       0x2e1481c4853aULL)

/* Initial connection interval 15-30 ms (units of 1.25 ms), the node's
 * preference; supervision timeout 4 s (units of 10 ms). */
#define CENTRAL_INT_MIN         (12U)
#define CENTRAL_INT_MAX         (24U)
#define CENTRAL_LATENCY         (0U)
#define CENTRAL_TIMEOUT         (400U)

/* Request retry rule (protocol.md 2): 1 s timeout, 3 tries. */
#define CENTRAL_REQ_TIMEOUT_MS  (1000)
#define CENTRAL_REQ_TRIES       (3U)

/* Largest request frame the node takes on Command. */
#define CENTRAL_REQ_MAX         (64U)

/* Smallest node -> host frame: len, id, seq, status, crc. */
#define CENTRAL_FRAME_MIN       (PROTO_RSP_OVERHEAD)

/* ---- Types ------------------------------------------------------------- */

typedef enum
{
    LINK_IDLE       = 0,   /* no connection object         */
    LINK_CONNECTING = 1,   /* bt_conn_le_create() running  */
    LINK_SETUP      = 2,   /* MTU, discovery, subscribing  */
    LINK_READY      = 3
} link_state_t;

typedef struct
{
    struct bt_conn                *conn;     /* under s_lock */
    link_state_t                   state;
    uint8_t                        node_id;
    int8_t                         rssi;
    bt_addr_le_t                   addr;
    uint16_t                       cmd_handle;
    uint8_t                        subscribed;
    struct bt_gatt_exchange_params mtu_params;
    struct bt_gatt_subscribe_params sub[CENTRAL_CH_COUNT];
    bool                           ev_seq_valid[CENTRAL_CH_COUNT];
    uint8_t                        ev_seq[CENTRAL_CH_COUNT];
    uint8_t                        next_seq;
    bool                           ver_pending;
    uint8_t                        ver_seq;
    uint8_t                        ver_tries;
} central_link_t;

typedef struct
{
    bool    is_sismo;
    uint8_t node_id;
} central_ad_t;

/* ---- State ------------------------------------------------------------- */

static const struct bt_uuid_128 s_uuid_svc  =
    BT_UUID_INIT_128(CENTRAL_UUID(1U));
static const struct bt_uuid_128 s_uuid_cmd  =
    BT_UUID_INIT_128(CENTRAL_UUID(2U));
static const struct bt_uuid_128 s_uuid_rsp  =
    BT_UUID_INIT_128(CENTRAL_UUID(3U));
static const struct bt_uuid_128 s_uuid_prev =
    BT_UUID_INIT_128(CENTRAL_UUID(4U));
static const struct bt_uuid_128 s_uuid_bulk =
    BT_UUID_INIT_128(CENTRAL_UUID(5U));

static const struct bt_uuid *const s_uuid_ch[CENTRAL_CH_COUNT] = {
    &s_uuid_rsp.uuid, &s_uuid_prev.uuid, &s_uuid_bulk.uuid
};

static const char *const s_ch_name[CENTRAL_CH_COUNT] = {
    "Response", "Preview", "Bulk"
};

static const struct bt_le_scan_param s_scan_param = {
    .type     = BT_LE_SCAN_TYPE_PASSIVE,
    .options  = BT_LE_SCAN_OPT_FILTER_DUPLICATE,
    .interval = BT_GAP_SCAN_FAST_INTERVAL,
    .window   = BT_GAP_SCAN_FAST_WINDOW,
};

static const struct bt_le_conn_param s_conn_param =
    BT_LE_CONN_PARAM_INIT(CENTRAL_INT_MIN, CENTRAL_INT_MAX,
                          CENTRAL_LATENCY, CENTRAL_TIMEOUT);

static const central_cb_t     *s_cb;
static struct k_spinlock       s_lock;
static central_link_t          s_link;
static central_stats_t         s_stats;     /* under s_lock */
static struct k_work           s_scan_work;
static struct k_work_delayable s_ver_work;

/* ---- Helpers ----------------------------------------------------------- */

static struct bt_conn *prv_conn_get(void)
{
    k_spinlock_key_t key  = k_spin_lock(&s_lock);
    struct bt_conn  *conn = NULL;

    if (s_link.conn != NULL)
    {
        conn = bt_conn_ref(s_link.conn);
    }
    k_spin_unlock(&s_lock, key);
    return conn;
}

static void prv_disconnect(struct bt_conn *conn, const char *why)
{
    int rc;

    LOG_WRN("node %u: %s, disconnecting", (unsigned int)s_link.node_id, why);
    rc = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    if ((rc != 0) && (rc != -ENOTCONN))
    {
        LOG_ERR("disconnect failed (%d)", rc);
    }
}

static void prv_log_link(struct bt_conn *conn)
{
    struct bt_conn_info info;
    int                 rc = bt_conn_get_info(conn, &info);

    if (rc != 0)
    {
        LOG_WRN("bt_conn_get_info failed (%d)", rc);
        return;
    }
    LOG_INF("node %u link: interval %u.%02u ms, latency %u, timeout %u ms, "
            "PHY tx %u rx %u (2 = 2M), data length tx %u rx %u, "
            "ATT MTU %u",
            (unsigned int)s_link.node_id,
            (unsigned int)(info.le.interval_us / 1000U),
            (unsigned int)((info.le.interval_us % 1000U) / 10U),
            (unsigned int)info.le.latency,
            (unsigned int)info.le.timeout * 10U,
            (unsigned int)info.le.phy->tx_phy,
            (unsigned int)info.le.phy->rx_phy,
            (unsigned int)info.le.data_len->tx_max_len,
            (unsigned int)info.le.data_len->rx_max_len,
            (unsigned int)bt_gatt_get_mtu(conn));
}

/* Ask for the 2M PHY if the link is not on it in both directions. */
static void prv_ensure_2m(struct bt_conn *conn)
{
    struct bt_conn_info info;
    int                 rc = bt_conn_get_info(conn, &info);

    if (rc != 0)
    {
        LOG_WRN("bt_conn_get_info failed (%d)", rc);
        return;
    }
    if ((info.le.phy->tx_phy == BT_GAP_LE_PHY_2M) &&
        (info.le.phy->rx_phy == BT_GAP_LE_PHY_2M))
    {
        return;
    }
    LOG_INF("node %u: not on 2M PHY, asking for it",
            (unsigned int)s_link.node_id);
    rc = bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M);
    if (rc != 0)
    {
        LOG_WRN("2M PHY request failed (%d)", rc);
    }
}

/* ---- Scanning ---------------------------------------------------------- */

static bool prv_ad_parse(struct bt_data *data, void *user_data)
{
    central_ad_t *ad = (central_ad_t *)user_data;
    uint8_t       id = 0U;

    if ((data->type == BT_DATA_NAME_COMPLETE) ||
        (data->type == BT_DATA_NAME_SHORTENED))
    {
        if (node_name_parse(data->data, data->data_len, &id) == 0)
        {
            ad->is_sismo = true;
            ad->node_id  = id;
        }
        return false;   /* name found: stop parsing */
    }
    return true;
}

static void prv_device_found(const bt_addr_le_t *addr, int8_t rssi,
                             uint8_t adv_type, struct net_buf_simple *buf)
{
    central_ad_t     ad   = { false, 0U };
    struct bt_conn  *conn = NULL;
    char             addr_str[BT_ADDR_LE_STR_LEN];
    k_spinlock_key_t key;
    int              rc;

    if (adv_type != BT_GAP_ADV_TYPE_ADV_IND)
    {
        return;   /* the node advertises connectable, undirected */
    }
    bt_data_parse(buf, prv_ad_parse, &ad);
    if (!ad.is_sismo)
    {
        return;
    }
    bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
    if (ad.node_id == 0U)
    {
        /* Once per scan (duplicate filter). RP-4: never connected. */
        LOG_WRN("%s advertises as SISMO (node_id 0): not connected, "
                "set its node ID first", addr_str);
        return;
    }
    if (s_link.state != LINK_IDLE)
    {
        return;
    }

    rc = bt_le_scan_stop();
    if ((rc != 0) && (rc != -EALREADY))
    {
        LOG_WRN("scan stop failed (%d)", rc);
        return;
    }
    s_link.state   = LINK_CONNECTING;
    s_link.node_id = ad.node_id;
    s_link.rssi    = rssi;
    bt_addr_le_copy(&s_link.addr, addr);
    LOG_INF("found SISMO-%u at %s, RSSI %d dBm: connecting",
            (unsigned int)ad.node_id, addr_str, (int)rssi);

    rc = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, &s_conn_param,
                           &conn);
    if (rc != 0)
    {
        LOG_WRN("connection create failed (%d)", rc);
        s_link.state = LINK_IDLE;
        (void)k_work_submit(&s_scan_work);
        return;
    }
    key = k_spin_lock(&s_lock);
    s_link.conn = conn;   /* keeps the reference bt_conn_le_create gave */
    k_spin_unlock(&s_lock, key);
}

static void prv_scan_work(struct k_work *work)
{
    int rc;

    (void)work;
    if (s_link.state != LINK_IDLE)
    {
        return;
    }
    rc = bt_le_scan_start(&s_scan_param, prv_device_found);
    if ((rc != 0) && (rc != -EALREADY))
    {
        LOG_ERR("scan start failed (%d)", rc);
    }
    else
    {
        LOG_INF("scanning for SISMO nodes");
    }
}

/* ---- GET_VERSION ------------------------------------------------------- */

static void prv_ver_work(struct k_work *work)
{
    uint8_t          frame[CENTRAL_REQ_MAX];
    size_t           len  = 0U;
    struct bt_conn  *conn = prv_conn_get();
    k_spinlock_key_t key;
    uint8_t          seq  = 0U;
    int              rc;

    (void)work;
    if (conn == NULL)
    {
        return;
    }
    /* First try: a seq the host has no GET_VERSION in flight with
     * (relay_protocol.md 4.1). Asked outside the lock: the hook locks. */
    if (!s_link.ver_pending)
    {
        seq = s_link.next_seq;
        while ((s_cb != NULL) && (s_cb->seq_busy != NULL) &&
               s_cb->seq_busy(s_link.node_id,
                              (uint8_t)PROTO_CMD_GET_VERSION, seq))
        {
            seq++;
        }
        s_link.next_seq = seq + 1U;
    }
    key = k_spin_lock(&s_lock);
    if (!s_link.ver_pending)
    {
        s_link.ver_pending = true;
        s_link.ver_tries   = 0U;
        s_link.ver_seq     = seq;
    }
    else if (s_link.ver_tries >= CENTRAL_REQ_TRIES)
    {
        s_link.ver_pending = false;
        k_spin_unlock(&s_lock, key);
        LOG_ERR("node %u: no GET_VERSION answer after %u tries",
                (unsigned int)s_link.node_id,
                (unsigned int)CENTRAL_REQ_TRIES);
        bt_conn_unref(conn);
        return;
    }
    else
    {
        /* retry: same seq, the node answers a repeat from its copy */
    }
    s_link.ver_tries++;
    seq = s_link.ver_seq;
    k_spin_unlock(&s_lock, key);

    if (proto_frame_build_request(frame, sizeof(frame),
                                  (uint8_t)PROTO_CMD_GET_VERSION, seq, NULL,
                                  0U, &len) != PROTO_FRAME_OK)
    {
        LOG_ERR("GET_VERSION build failed");
        bt_conn_unref(conn);
        return;
    }
    rc = bt_gatt_write_without_response(conn, s_link.cmd_handle, frame,
                                        (uint16_t)len, false);
    bt_conn_unref(conn);
    if (rc != 0)
    {
        LOG_WRN("GET_VERSION write failed (%d)", rc);
    }
    (void)k_work_reschedule(&s_ver_work, K_MSEC(CENTRAL_REQ_TIMEOUT_MS));
}

static void prv_on_response(const uint8_t *data, uint16_t length)
{
    proto_frame_t    f;
    node_version_t   ver;
    k_spinlock_key_t key;
    bool             mine;

    if (proto_frame_parse_response(data, length, &f) != PROTO_FRAME_OK)
    {
        key = k_spin_lock(&s_lock);
        s_stats.bad_frames++;
        k_spin_unlock(&s_lock, key);
        LOG_WRN("node %u: bad response frame (%u bytes)",
                (unsigned int)s_link.node_id, (unsigned int)length);
        return;
    }

    key  = k_spin_lock(&s_lock);
    mine = s_link.ver_pending && (f.id == (uint8_t)PROTO_CMD_GET_VERSION) &&
           (f.seq == s_link.ver_seq);
    if (mine)
    {
        s_link.ver_pending = false;
    }
    k_spin_unlock(&s_lock, key);

    if (!mine)
    {
        /* A host request's answer: to the relay, unchanged. */
        LOG_DBG("node %u: response id 0x%02x seq %u status 0x%02x",
                (unsigned int)s_link.node_id, (unsigned int)f.id,
                (unsigned int)f.seq, (unsigned int)f.status);
        if ((s_cb != NULL) && (s_cb->frame != NULL))
        {
            s_cb->frame(s_link.node_id, CENTRAL_CH_RESPONSE, data, length);
        }
        return;
    }
    (void)k_work_cancel_delayable(&s_ver_work);
    if (f.status != (uint8_t)PROTO_ST_OK)
    {
        LOG_WRN("node %u: GET_VERSION status 0x%02x",
                (unsigned int)s_link.node_id, (unsigned int)f.status);
    }
    else if (node_version_decode(f.payload, f.payload_len, &ver) != 0)
    {
        LOG_WRN("node %u: GET_VERSION payload %u bytes, expected %u",
                (unsigned int)s_link.node_id, (unsigned int)f.payload_len,
                (unsigned int)NODE_VERSION_PAYLOAD_LEN);
    }
    else
    {
        LOG_INF("node %u: firmware %u.%u.%u-%s (%s), protocol %u, "
                "max frame %u bytes", (unsigned int)s_link.node_id,
                (unsigned int)ver.major, (unsigned int)ver.minor,
                (unsigned int)ver.patch, ver.extra, ver.git_hash,
                (unsigned int)ver.protocol_version,
                (unsigned int)ver.max_frame_len);
    }
}

/* ---- Notifications and subscriptions ----------------------------------- */

static uint8_t prv_notify(struct bt_conn *conn,
                          struct bt_gatt_subscribe_params *params,
                          const void *data, uint16_t length)
{
    const uint8_t   *frame = (const uint8_t *)data;
    k_spinlock_key_t key;
    central_ch_t     ch;
    uint8_t          gap;

    (void)conn;
    if (data == NULL)
    {
        params->value_handle = 0U;   /* unsubscribed (link lost) */
        return BT_GATT_ITER_STOP;
    }
    ch = (central_ch_t)(params - &s_link.sub[0]);
    if ((ch >= CENTRAL_CH_COUNT) || (length < CENTRAL_FRAME_MIN))
    {
        key = k_spin_lock(&s_lock);
        s_stats.bad_frames++;
        k_spin_unlock(&s_lock, key);
        return BT_GATT_ITER_CONTINUE;
    }

    if (ch == CENTRAL_CH_RESPONSE)
    {
        key = k_spin_lock(&s_lock);
        s_stats.responses++;
        k_spin_unlock(&s_lock, key);
        prv_on_response(frame, length);
        return BT_GATT_ITER_CONTINUE;
    }

    /* Events: count them, and the seq gaps of each stream, then forward
     * them unchanged. The CRC is not checked here: the host checks it. */
    key = k_spin_lock(&s_lock);
    if (s_link.ev_seq_valid[ch])
    {
        gap = (uint8_t)(frame[3] - s_link.ev_seq[ch] - 1U);
        if ((ch == CENTRAL_CH_PREVIEW) && (gap != 0U))
        {
            s_stats.preview_gaps += (uint32_t)gap;
        }
    }
    s_link.ev_seq[ch]       = frame[3];
    s_link.ev_seq_valid[ch] = true;
    if (ch == CENTRAL_CH_PREVIEW)
    {
        s_stats.preview_events++;
        s_stats.preview_bytes += (uint32_t)length;
    }
    else
    {
        s_stats.bulk_events++;
        s_stats.bulk_bytes += (uint32_t)length;
    }
    k_spin_unlock(&s_lock, key);
    if ((s_cb != NULL) && (s_cb->frame != NULL))
    {
        s_cb->frame(s_link.node_id, ch, frame, length);
    }
    return BT_GATT_ITER_CONTINUE;
}

static void prv_subscribed(struct bt_conn *conn, uint8_t err,
                           struct bt_gatt_subscribe_params *params)
{
    central_ch_t     ch = (central_ch_t)(params - &s_link.sub[0]);
    k_spinlock_key_t key;

    if ((err != 0U) || (ch >= CENTRAL_CH_COUNT))
    {
        LOG_ERR("subscribe failed (ATT 0x%02x)", (unsigned int)err);
        prv_disconnect(conn, "subscribe failed");
        return;
    }
    if (params->value == 0U)
    {
        return;   /* unsubscribe confirmed */
    }
    s_link.subscribed++;
    LOG_INF("node %u: %s notifications on", (unsigned int)s_link.node_id,
            s_ch_name[ch]);
    if (s_link.subscribed == (uint8_t)CENTRAL_CH_COUNT)
    {
        s_link.state = LINK_READY;
        key = k_spin_lock(&s_lock);
        s_stats.ready   = true;
        s_stats.node_id = s_link.node_id;
        k_spin_unlock(&s_lock, key);
        LOG_INF("node %u ready", (unsigned int)s_link.node_id);
        prv_log_link(conn);
        prv_ensure_2m(conn);
        if ((s_cb != NULL) && (s_cb->link != NULL))
        {
            s_cb->link(s_link.node_id, 0U, true, 0U);
        }
        (void)k_work_reschedule(&s_ver_work, K_NO_WAIT);
    }
}

static int prv_subscribe(struct bt_conn *conn, central_ch_t ch,
                         uint16_t value_handle, uint16_t ccc_handle)
{
    struct bt_gatt_subscribe_params *p = &s_link.sub[ch];

    (void)memset(p, 0, sizeof(*p));
    p->notify       = prv_notify;
    p->subscribe    = prv_subscribed;
    p->value_handle = value_handle;
    p->ccc_handle   = ccc_handle;
    p->value        = BT_GATT_CCC_NOTIFY;
    return bt_gatt_subscribe(conn, p);
}

/* ---- Discovery --------------------------------------------------------- */

/* Value handle of a characteristic and, if ccc is not NULL, its CCC. */
static int prv_find_chrc(struct bt_gatt_dm *dm, const struct bt_uuid *uuid,
                         uint8_t props, uint16_t *value, uint16_t *ccc)
{
    const struct bt_gatt_dm_attr *chrc = bt_gatt_dm_char_by_uuid(dm, uuid);
    const struct bt_gatt_dm_attr *desc;
    const struct bt_gatt_chrc    *val;

    if (chrc == NULL)
    {
        return -ENOENT;
    }
    val = bt_gatt_dm_attr_chrc_val(chrc);
    if ((val == NULL) || ((val->properties & props) == 0U))
    {
        return -EINVAL;
    }
    desc = bt_gatt_dm_desc_by_uuid(dm, chrc, uuid);
    if (desc == NULL)
    {
        return -ENOENT;
    }
    *value = desc->handle;
    if (ccc != NULL)
    {
        desc = bt_gatt_dm_desc_by_uuid(dm, chrc, BT_UUID_GATT_CCC);
        if (desc == NULL)
        {
            return -ENOENT;
        }
        *ccc = desc->handle;
    }
    return 0;
}

static void prv_dm_completed(struct bt_gatt_dm *dm, void *context)
{
    struct bt_conn *conn = bt_gatt_dm_conn_get(dm);
    uint16_t        value[CENTRAL_CH_COUNT];
    uint16_t        ccc[CENTRAL_CH_COUNT];
    uint16_t        cmd = 0U;
    int             rc;
    uint32_t        i;

    (void)context;
    rc = prv_find_chrc(dm, &s_uuid_cmd.uuid,
                       BT_GATT_CHRC_WRITE_WITHOUT_RESP, &cmd, NULL);
    for (i = 0U; (rc == 0) && (i < (uint32_t)CENTRAL_CH_COUNT); i++)
    {
        rc = prv_find_chrc(dm, s_uuid_ch[i], BT_GATT_CHRC_NOTIFY, &value[i],
                           &ccc[i]);
    }
    if (bt_gatt_dm_data_release(dm) != 0)
    {
        LOG_WRN("discovery data release failed");
    }
    if (rc != 0)
    {
        LOG_ERR("SISMO characteristics incomplete (%d)", rc);
        prv_disconnect(conn, "service incomplete");
        return;
    }

    s_link.cmd_handle = cmd;
    s_link.subscribed = 0U;
    LOG_INF("node %u: SISMO service found (Command handle 0x%04x)",
            (unsigned int)s_link.node_id, (unsigned int)cmd);
    for (i = 0U; i < (uint32_t)CENTRAL_CH_COUNT; i++)
    {
        rc = prv_subscribe(conn, (central_ch_t)i, value[i], ccc[i]);
        if (rc != 0)
        {
            LOG_ERR("subscribe %s failed (%d)", s_ch_name[i], rc);
            prv_disconnect(conn, "subscribe failed");
            return;
        }
    }
}

static void prv_dm_not_found(struct bt_conn *conn, void *context)
{
    (void)context;
    prv_disconnect(conn, "no SISMO service");
}

static void prv_dm_error(struct bt_conn *conn, int err, void *context)
{
    (void)context;
    LOG_ERR("discovery failed (%d)", err);
    prv_disconnect(conn, "discovery failed");
}

static const struct bt_gatt_dm_cb s_dm_cb = {
    .completed         = prv_dm_completed,
    .service_not_found = prv_dm_not_found,
    .error_found       = prv_dm_error,
};

static void prv_mtu_done(struct bt_conn *conn, uint8_t err,
                         struct bt_gatt_exchange_params *params)
{
    int rc;

    (void)params;
    if (err != 0U)
    {
        LOG_WRN("ATT MTU exchange failed (0x%02x)", (unsigned int)err);
    }
    LOG_INF("node %u: ATT MTU %u (max frame %u)",
            (unsigned int)s_link.node_id, (unsigned int)bt_gatt_get_mtu(conn),
            (unsigned int)(bt_gatt_get_mtu(conn) - 3U));
    rc = bt_gatt_dm_start(conn, &s_uuid_svc.uuid, &s_dm_cb, NULL);
    if (rc != 0)
    {
        LOG_ERR("discovery start failed (%d)", rc);
        prv_disconnect(conn, "discovery start failed");
    }
}

/* ---- Connection callbacks ---------------------------------------------- */

static void prv_connected(struct bt_conn *conn, uint8_t err)
{
    k_spinlock_key_t key;
    int              rc;

    if (conn != s_link.conn)
    {
        return;
    }
    if (err != 0U)
    {
        LOG_WRN("connection to node %u failed (0x%02x)",
                (unsigned int)s_link.node_id, (unsigned int)err);
        key = k_spin_lock(&s_lock);
        s_link.conn = NULL;
        k_spin_unlock(&s_lock, key);
        s_link.state = LINK_IDLE;
        bt_conn_unref(conn);   /* scanning restarts when it is recycled */
        return;
    }

    s_link.state = LINK_SETUP;
    (void)memset(s_link.ev_seq_valid, 0, sizeof(s_link.ev_seq_valid));
    key = k_spin_lock(&s_lock);
    s_stats.connects++;
    s_stats.node_id = s_link.node_id;
    k_spin_unlock(&s_lock, key);
    LOG_INF("connected to node %u", (unsigned int)s_link.node_id);

    /* No PHY request here: the node asks for 2M on connection, and two
     * requests at once collide (HCI 0x3A, controller busy, seen in R3).
     * prv_ensure_2m() asks once the link is ready if it is not on 2M. */
    rc = bt_conn_le_data_len_update(conn, BT_LE_DATA_LEN_PARAM_MAX);
    if (rc != 0)
    {
        LOG_WRN("data length request failed (%d)", rc);
    }
    s_link.mtu_params.func = prv_mtu_done;
    rc = bt_gatt_exchange_mtu(conn, &s_link.mtu_params);
    if (rc != 0)
    {
        LOG_ERR("ATT MTU exchange start failed (%d)", rc);
        prv_disconnect(conn, "MTU exchange failed");
    }
}

static void prv_disconnected(struct bt_conn *conn, uint8_t reason)
{
    k_spinlock_key_t key;
    bool             was_ready = (s_link.state == LINK_READY);

    if (conn != s_link.conn)
    {
        return;
    }
    LOG_INF("node %u disconnected (reason 0x%02x)",
            (unsigned int)s_link.node_id, (unsigned int)reason);
    (void)k_work_cancel_delayable(&s_ver_work);
    key = k_spin_lock(&s_lock);
    s_link.conn        = NULL;
    s_link.ver_pending = false;
    s_stats.ready      = false;
    k_spin_unlock(&s_lock, key);
    s_link.state      = LINK_IDLE;
    s_link.subscribed = 0U;
    if (was_ready && (s_cb != NULL) && (s_cb->link != NULL))
    {
        s_cb->link(s_link.node_id, 0U, false, reason);
    }
    bt_conn_unref(conn);   /* scanning restarts when it is recycled */
}

static void prv_recycled(void)
{
    (void)k_work_submit(&s_scan_work);
}

static bool prv_param_req(struct bt_conn *conn, struct bt_le_conn_param *p)
{
    (void)conn;
    LOG_INF("node %u asks for interval %u-%u (1.25 ms units), latency %u, "
            "timeout %u ms: accepted", (unsigned int)s_link.node_id,
            (unsigned int)p->interval_min, (unsigned int)p->interval_max,
            (unsigned int)p->latency, (unsigned int)p->timeout * 10U);
    return true;
}

static void prv_param_updated(struct bt_conn *conn, uint16_t interval,
                              uint16_t latency, uint16_t timeout)
{
    (void)conn;
    LOG_INF("node %u: interval %u.%02u ms, latency %u, timeout %u ms",
            (unsigned int)s_link.node_id,
            (unsigned int)((interval * 125U) / 100U),
            (unsigned int)((interval * 125U) % 100U),
            (unsigned int)latency, (unsigned int)timeout * 10U);
}

static void prv_phy_updated(struct bt_conn *conn,
                            struct bt_conn_le_phy_info *param)
{
    (void)conn;
    LOG_INF("node %u: PHY tx %u rx %u (2 = 2M)",
            (unsigned int)s_link.node_id, (unsigned int)param->tx_phy,
            (unsigned int)param->rx_phy);
}

static void prv_data_len_updated(struct bt_conn *conn,
                                 struct bt_conn_le_data_len_info *info)
{
    (void)conn;
    LOG_INF("node %u: data length tx %u B / %u us, rx %u B / %u us",
            (unsigned int)s_link.node_id, (unsigned int)info->tx_max_len,
            (unsigned int)info->tx_max_time, (unsigned int)info->rx_max_len,
            (unsigned int)info->rx_max_time);
}

BT_CONN_CB_DEFINE(s_conn_cb) = {
    .connected           = prv_connected,
    .disconnected        = prv_disconnected,
    .recycled            = prv_recycled,
    .le_param_req        = prv_param_req,
    .le_param_updated    = prv_param_updated,
    .le_phy_updated      = prv_phy_updated,
    .le_data_len_updated = prv_data_len_updated,
};

/* ---- Public API -------------------------------------------------------- */

int32_t central_init(const central_cb_t *cb)
{
    int rc;

    s_cb = cb;
    k_work_init(&s_scan_work, prv_scan_work);
    k_work_init_delayable(&s_ver_work, prv_ver_work);

    rc = bt_enable(NULL);
    if (rc != 0)
    {
        LOG_ERR("Bluetooth enable failed (%d)", rc);
        return (int32_t)rc;
    }
    rc = bt_le_scan_start(&s_scan_param, prv_device_found);
    if (rc != 0)
    {
        LOG_ERR("scan start failed (%d)", rc);
        return (int32_t)rc;
    }
    LOG_INF("scanning for SISMO nodes");
    return 0;
}

/* A reference to the connection if node_id is ready on it, else NULL. */
static struct bt_conn *prv_ready_conn(uint8_t node_id)
{
    k_spinlock_key_t key  = k_spin_lock(&s_lock);
    struct bt_conn  *conn = NULL;

    if ((s_link.conn != NULL) && s_stats.ready && (node_id != 0U) &&
        (s_stats.node_id == node_id))
    {
        conn = bt_conn_ref(s_link.conn);
    }
    k_spin_unlock(&s_lock, key);
    return conn;
}

int32_t central_send(uint8_t node_id, const uint8_t *frame, uint16_t len)
{
    struct bt_conn  *conn;
    k_spinlock_key_t key;
    bool             clash;
    int              rc;

    if ((frame == NULL) || (len < PROTO_REQ_OVERHEAD) ||
        (len > CENTRAL_REQ_MAX))
    {
        return -EINVAL;
    }
    conn = prv_ready_conn(node_id);
    if (conn == NULL)
    {
        return -ENOENT;
    }
    key   = k_spin_lock(&s_lock);
    clash = s_link.ver_pending &&
            (frame[2] == (uint8_t)PROTO_CMD_GET_VERSION) &&
            (frame[3] == s_link.ver_seq);
    k_spin_unlock(&s_lock, key);
    if (clash)
    {
        bt_conn_unref(conn);
        return -EBUSY;
    }
    rc = bt_gatt_write_without_response(conn, s_link.cmd_handle, frame, len,
                                        false);
    bt_conn_unref(conn);
    return (int32_t)rc;
}

bool central_is_ready(uint8_t node_id)
{
    struct bt_conn *conn = prv_ready_conn(node_id);

    if (conn == NULL)
    {
        return false;
    }
    bt_conn_unref(conn);
    return true;
}

size_t central_ready_nodes(uint8_t *ids, size_t cap)
{
    k_spinlock_key_t key;
    size_t           n = 0U;

    if ((ids == NULL) || (cap == 0U))
    {
        return 0U;
    }
    key = k_spin_lock(&s_lock);
    if ((s_link.conn != NULL) && s_stats.ready)
    {
        ids[0] = s_stats.node_id;
        n      = 1U;
    }
    k_spin_unlock(&s_lock, key);
    return n;
}

size_t central_links(central_link_info_t *out, size_t cap)
{
    struct bt_conn     *conn = prv_conn_get();
    struct bt_conn_info info;
    link_state_t        st   = s_link.state;

    if ((out == NULL) || (cap == 0U) || (conn == NULL))
    {
        if (conn != NULL)
        {
            bt_conn_unref(conn);
        }
        return 0U;
    }
    (void)memset(out, 0, sizeof(*out));
    out->slot         = 0U;
    out->node_id      = s_link.node_id;
    out->rssi_dbm     = s_link.rssi;
    (void)memcpy(out->bt_addr, s_link.addr.a.val, sizeof(out->bt_addr));
    out->bt_addr_type = (s_link.addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U;
    if (st == LINK_READY)
    {
        out->link_state = CENTRAL_LS_READY;
    }
    else if (st == LINK_SETUP)
    {
        out->link_state = CENTRAL_LS_SETUP;
    }
    else
    {
        out->link_state = CENTRAL_LS_CONNECTING;
    }
    if ((st != LINK_CONNECTING) && (bt_conn_get_info(conn, &info) == 0))
    {
        out->interval_1250us = (uint16_t)(info.le.interval_us / 1250U);
        out->phy = (uint8_t)((info.le.phy->tx_phy & 0x0FU) |
                             ((info.le.phy->rx_phy & 0x0FU) << 4));
        out->att_mtu = bt_gatt_get_mtu(conn);
    }
    bt_conn_unref(conn);
    return 1U;
}

void central_get_stats(central_stats_t *stats)
{
    k_spinlock_key_t key;

    if (stats == NULL)
    {
        return;
    }
    key    = k_spin_lock(&s_lock);
    *stats = s_stats;
    k_spin_unlock(&s_lock, key);
}
