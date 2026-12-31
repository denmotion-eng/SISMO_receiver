/**
 * @file    central.c
 * @brief   BLE central of the SISMO nodes (step R3: one node; R4: frames
 *          to and from the relay; R5: up to 4 nodes, node list, R_SCAN,
 *          interval policy).
 *
 * Flow per link (one slot of NT_SLOTS):
 *   scan (passive) -> a "SISMO-<id>" advertiser the node list allows, id
 *   1-254, not already linked, not in its back-off -> connect
 *   -> security level 2 first (step R8, SISMO_node docs/security.md 5): a
 *      bonded node encrypts with the stored key, a new one pairs (LE Secure
 *      Connections, Just Works). Refused (pairing not allowed, or the link
 *      never established: the node's accept list filters the receiver
 *      out): no retry for 60 s. Key missing (the node dropped its bond):
 *      the receiver deletes its own bond and pairs again at the next
 *      connection.
 *   -> ATT MTU exchange and data length 251 requested (2M PHY: the node
 *      asks for it; the receiver asks only if the ready link is not on it)
 *   -> discover the SISMO service (NCS GATT discovery manager)
 *   -> subscribe to Response, Preview and Bulk -> ready
 *   -> GET_VERSION, GET_IDENTITY (wheel), REC_STATUS, GET_TIME
 *      (sync_state) -> announced to the relay
 *   -> polls for as long as the link lasts (step R6): REC_STATUS and
 *      GET_TIME in turn, one a second. Whether a node records (these and
 *      the host's REC_* answers) sets the clock's hold (relay_protocol.md
 *      7); a change of sync_state is announced again (RP-14).
 *   -> SYNC_BEACON once a second (R6, method D), slot x 250 ms past each
 *      second of uptime, with the link's newest anchor point on the
 *      receiver clock, while that clock sends beacons (timesync.md 7).
 * Links are set up one at a time: the discovery manager has one instance,
 * and scanning stops while a connection is created. A link loss frees its
 * slot; scanning resumes, so the node is reconnected on its own.
 *
 * Scanning (relay_protocol.md 5 and 6): during R_SCAN, fast; otherwise
 * only while a slot is free and a node the list allows is missing (with an
 * empty list, while fewer than 4 are linked): fast with no link, slow with
 * links. Paused during a download, which keeps the radio time. The duplicate
 * filter is off, so a node with a node_id already linked is seen again and
 * again and stays in the duplicate table while it advertises.
 *
 * Intervals (section 4.4): links start at 15-30 ms, the node's preference.
 * While one node downloads (its own request, 7.5-15 ms, accepted), the
 * others are asked for 60 ms and their own requests are refused; at the
 * end they are asked for 15-30 ms again.
 *
 * Relay: every node frame but the answers to the receiver's own requests
 * goes to the relay's frame hook; central_send() writes host requests to
 * a node. The receiver's own seq avoids the host's requests in flight.
 *
 * Threads: scan, connection and GATT callbacks run in the Bluetooth host
 * threads; own requests and scan control on the system workqueue;
 * central_send() and the queries in the relay thread. s_lock guards the
 * link fields other threads read (conn, state, node_id, wheel, own request
 * state, stats), the node list and the duplicate table.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/crypto.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>

#include <bluetooth/gatt_dm.h>

#include "anchor.h"
#include "beacon.h"
#include "central.h"
#include "node_name.h"
#include "node_table.h"
#include "node_version.h"
#include "pair_policy.h"
#include "proto_defs.h"
#include "proto_frame.h"
#include "relay_core.h"
#include "timesync.h"

LOG_MODULE_REGISTER(central, LOG_LEVEL_INF);

/* ---- Constants --------------------------------------------------------- */

#define CENTRAL_UUID(n) \
    BT_UUID_128_ENCODE(0x60160000U + (n), 0x02faU, 0x4f83U, 0x9fdeU, \
                       0x2e1481c4853aULL)

/* Supervision timeout 4 s (units of 10 ms). */
#define CENTRAL_LATENCY         (0U)
#define CENTRAL_TIMEOUT         (400U)

/* Request retry rule (protocol.md 2): 1 s timeout, 3 tries. */
#define CENTRAL_REQ_TIMEOUT_MS  (1000)
#define CENTRAL_REQ_TRIES       (3U)

/* Polls (step R6): one request a second per node, REC_STATUS and GET_TIME
 * in turn, so each every 2 s (RP-14 starting value); the first poll of a
 * slot is offset by a quarter of that, so the four links never poll in the
 * same second's slice. */
#define CENTRAL_POLL_MS         (1000)
#define CENTRAL_POLL_STAGGER_MS (250)

/* Smallest ATT MTU of a live link (BLE default); 0 when the link is gone. */
#define CENTRAL_ATT_MIN_MTU     (23U)

/* Largest request frame of the receiver's own (beacons, polls, queries). */
#define CENTRAL_REQ_MAX         (64U)

/* Smallest node -> host frame: len, id, seq, status, crc. */
#define CENTRAL_FRAME_MIN       (PROTO_RSP_OVERHEAD)

/* GET_IDENTITY payload: node_id, wheel. */
#define CENTRAL_IDENTITY_LEN    (2U)

/* Advertised name, longest kept (a legacy ADV payload is 31 bytes). */
#define CENTRAL_NAME_MAX        (29U)

/* Scan with links: 30 ms window every 320 ms (about 9 % of the radio). */
#define CENTRAL_SCAN_SLOW_INTERVAL  (0x0200U)
#define CENTRAL_SCAN_SLOW_WINDOW    (0x0030U)

/* central_stop(): longest wait for the links to close (ms). */
#define CENTRAL_STOP_WAIT_MS    (500U)

/* Settings keys: the node list, and the node_id last seen at each bonded
 * address (step R8). */
#define CENTRAL_SETTINGS_ROOT   "sismo"
#define CENTRAL_SETTINGS_NODES  "sismo/nodes"
#define CENTRAL_SETTINGS_BONDS  "sismo/bondids"

/* pair_policy.h names Zephyr's error, without including Zephyr. */
BUILD_ASSERT(PP_ERR_KEY_MISSING ==
             (uint8_t)BT_SECURITY_ERR_PIN_OR_KEY_MISSING, "key missing");
BUILD_ASSERT(PP_HCI_CONN_FAIL == BT_HCI_ERR_CONN_FAIL_TO_ESTAB, "0x3E");
BUILD_ASSERT(PP_SEEN_MAX >= CONFIG_BT_MAX_PAIRED, "a node_id per bond");

/* ---- Types ------------------------------------------------------------- */

typedef enum
{
    LINK_IDLE       = 0,   /* free slot                    */
    LINK_CONNECTING = 1,   /* bt_conn_le_create() running  */
    LINK_SETUP      = 2,   /* MTU, discovery, subscribing  */
    LINK_READY      = 3
} link_state_t;

typedef struct
{
    struct bt_conn                 *conn;
    link_state_t                    state;
    uint8_t                         slot;
    uint8_t                         node_id;
    uint8_t                         wheel;
    int8_t                          rssi;
    bool                            slowed;  /* moved to 60 ms for a download */
    bt_addr_le_t                    addr;
    uint16_t                        cmd_handle;
    uint8_t                         subscribed;
    struct bt_gatt_exchange_params  mtu_params;
    struct bt_gatt_subscribe_params sub[CENTRAL_CH_COUNT];
    bool                            ev_seq_valid[CENTRAL_CH_COUNT];
    uint8_t                         ev_seq[CENTRAL_CH_COUNT];
    uint8_t                         next_seq;
    /* The receiver's own requests after connecting (s_own_ids). */
    uint8_t                         own_step;
    bool                            own_pending;
    uint8_t                         own_seq;
    uint8_t                         own_tries;
    bool                            polling;     /* announced: polls run */
    uint8_t                         sync_state;  /* GET_TIME, NT_SYNC_UNKNOWN */
    uint32_t                        time_answers; /* GET_TIME answers read  */
    bool                            time_asap;   /* refresh: GET_TIME next */
    uint8_t                         proto_ver;   /* GET_VERSION, 0 unknown  */
    /* Security (step R8): encrypted once on this link; the error seen. */
    bool                            secured;
    uint8_t                         security;    /* CENTRAL_SEC_*           */
    uint8_t                         sec_err;     /* bt_security_err, 0 none */
    struct k_work_delayable         own_work;
    /* SYNC_BEACON (R6, method D): one a second, slot x 250 ms past the
     * second. */
    struct k_work_delayable         beacon_work;
    uint32_t                        beacon_seq;
    bool                            beacon_on;   /* last try sent one */
    central_stats_t                 stats;
} central_link_t;

typedef struct
{
    bool    is_sismo;
    uint8_t node_id;
    uint8_t name[CENTRAL_NAME_MAX];
    size_t  name_len;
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

/* Requests the receiver makes itself once a link is ready (read-only,
 * relay_protocol.md 4.1): each once in order, then the link is announced
 * with its sync_state, then the last two in turn for as long as the link
 * lasts (the polls, section 7 and RP-14). */
static const uint8_t s_own_ids[] = {
    (uint8_t)PROTO_CMD_GET_VERSION, (uint8_t)PROTO_CMD_GET_IDENTITY,
    (uint8_t)PROTO_CMD_REC_STATUS,  (uint8_t)PROTO_CMD_GET_TIME
};
#define CENTRAL_OWN_COUNT   (ARRAY_SIZE(s_own_ids))
#define CENTRAL_POLL_FIRST  (2U)
BUILD_ASSERT((CENTRAL_OWN_COUNT - CENTRAL_POLL_FIRST) == 2U,
             "the polls alternate two requests");

static const struct bt_le_scan_param s_scan_fast = {
    .type     = BT_LE_SCAN_TYPE_PASSIVE,
    .options  = BT_LE_SCAN_OPT_NONE,
    .interval = BT_GAP_SCAN_FAST_INTERVAL,
    .window   = BT_GAP_SCAN_FAST_WINDOW,
};

static const struct bt_le_scan_param s_scan_slow = {
    .type     = BT_LE_SCAN_TYPE_PASSIVE,
    .options  = BT_LE_SCAN_OPT_NONE,
    .interval = CENTRAL_SCAN_SLOW_INTERVAL,
    .window   = CENTRAL_SCAN_SLOW_WINDOW,
};

static const central_cb_t     *s_cb;
static struct k_spinlock       s_lock;
static central_link_t          s_links[NT_SLOTS];
static nt_list_t               s_list;        /* under s_lock */
static nt_dups_t               s_dups;        /* under s_lock */
static nt_rec_t                s_rec;         /* under s_lock */
static uint32_t                s_connects;    /* under s_lock */
static uint32_t                s_boot_id;     /* SYNC_BEACON boot_id */
static pp_backoff_t            s_backoff;     /* under s_lock (R8) */
static pp_seen_t               s_seen;        /* under s_lock (R8) */

/* Bonds (step R8), system workqueue: a key-missing node's bond deleted,
 * and the node_id table saved (settings writes, not from the BT threads). */
static struct k_work           s_unpair_work;
static bt_addr_le_t            s_unpair_addr;  /* under s_lock */
static bool                    s_unpair_due;   /* under s_lock */
static struct k_work           s_seen_work;

/* Scan control: system workqueue, and device_found (BT RX thread). */
static struct k_work_delayable s_scan_work;
static volatile bool           s_stopped;   /* central_stop(): reboot */
static bool                    s_scan_on;
static bool                    s_scan_is_fast;
static int64_t                 s_rscan_until_ms;   /* R_SCAN end, 0 none */
static nt_seen_t               s_rscan_seen;
static nt_seen_t               s_warned;           /* node_id 0 warnings */
static uint8_t                 s_dl_node;          /* 0: no download */
static struct k_work           s_dl_work;

static void prv_dl_work(struct k_work *work);

/* ---- Helpers ----------------------------------------------------------- */

static void prv_scan_kick(void)
{
    (void)k_work_reschedule(&s_scan_work, K_NO_WAIT);
}

static central_link_t *prv_link_by_conn(const struct bt_conn *conn)
{
    central_link_t *l = NULL;
    uint32_t        i;

    for (i = 0U; (i < NT_SLOTS) && (l == NULL); i++)
    {
        if ((s_links[i].state != LINK_IDLE) && (s_links[i].conn == conn))
        {
            l = &s_links[i];
        }
    }
    return l;
}

/* A reference to the link's connection, or NULL. */
static struct bt_conn *prv_link_conn(central_link_t *l)
{
    k_spinlock_key_t key  = k_spin_lock(&s_lock);
    struct bt_conn  *conn = NULL;

    if (l->conn != NULL)
    {
        conn = bt_conn_ref(l->conn);
    }
    k_spin_unlock(&s_lock, key);
    return conn;
}

/* The ready link of node_id, with a connection reference, or NULL. */
static central_link_t *prv_ready_link(uint8_t node_id, struct bt_conn **conn)
{
    k_spinlock_key_t key = k_spin_lock(&s_lock);
    central_link_t  *l   = NULL;
    uint32_t         i;

    for (i = 0U; (i < NT_SLOTS) && (l == NULL) && (node_id != 0U); i++)
    {
        if ((s_links[i].state == LINK_READY) &&
            (s_links[i].node_id == node_id) && (s_links[i].conn != NULL))
        {
            l = &s_links[i];
            if (conn != NULL)
            {
                *conn = bt_conn_ref(l->conn);
            }
        }
    }
    k_spin_unlock(&s_lock, key);
    return l;
}

static void prv_disconnect(central_link_t *l, struct bt_conn *conn,
                           const char *why)
{
    int rc;

    LOG_WRN("node %u: %s, disconnecting", (unsigned int)l->node_id, why);
    rc = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    if ((rc != 0) && (rc != -ENOTCONN))
    {
        LOG_ERR("disconnect failed (%d)", rc);
    }
}

static void prv_log_link(central_link_t *l, struct bt_conn *conn)
{
    struct bt_conn_info info;
    int                 rc = bt_conn_get_info(conn, &info);

    if (rc != 0)
    {
        LOG_WRN("bt_conn_get_info failed (%d)", rc);
        return;
    }
    LOG_INF("node %u link (slot %u): interval %u.%02u ms, latency %u, "
            "timeout %u ms, PHY tx %u rx %u (2 = 2M), data length tx %u "
            "rx %u, ATT MTU %u",
            (unsigned int)l->node_id, (unsigned int)l->slot,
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
static void prv_ensure_2m(central_link_t *l, struct bt_conn *conn)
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
            (unsigned int)l->node_id);
    rc = bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M);
    if (rc != 0)
    {
        LOG_WRN("2M PHY request failed (%d)", rc);
    }
}

/* Ask a link for an interval range (units of 1.25 ms). */
static void prv_param_update(central_link_t *l, struct bt_conn *conn,
                             uint16_t min, uint16_t max)
{
    const struct bt_le_conn_param p =
        BT_LE_CONN_PARAM_INIT(min, max, CENTRAL_LATENCY, CENTRAL_TIMEOUT);
    int rc = bt_conn_le_param_update(conn, &p);

    if ((rc != 0) && (rc != -EALREADY))
    {
        LOG_WRN("node %u: interval request failed (%d)",
                (unsigned int)l->node_id, rc);
    }
}

/* RSSI of a link, read from the controller (HCI Read RSSI). */
static int8_t prv_read_rssi(struct bt_conn *conn, int8_t fallback)
{
    struct bt_hci_cp_read_rssi *cp;
    struct bt_hci_rp_read_rssi *rp;
    struct net_buf             *buf;
    struct net_buf             *rsp = NULL;
    uint16_t                    handle;
    int8_t                      rssi = fallback;

    if (bt_hci_get_conn_handle(conn, &handle) != 0)
    {
        return fallback;
    }
    buf = bt_hci_cmd_alloc(K_MSEC(100));
    if (buf == NULL)
    {
        return fallback;
    }
    cp = net_buf_add(buf, sizeof(*cp));
    cp->handle = sys_cpu_to_le16(handle);
    if (bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, buf, &rsp) == 0)
    {
        rp = (struct bt_hci_rp_read_rssi *)rsp->data;
        if (rp->status == 0U)
        {
            rssi = rp->rssi;
        }
        net_buf_unref(rsp);
    }
    return rssi;
}

/* ---- Settings: the node list (RP-4) ------------------------------------ */

static int prv_settings_set(const char *name, size_t len,
                            settings_read_cb read_cb, void *cb_arg)
{
    uint8_t          buf[1U + NT_LIST_MAX];
    uint8_t          sbuf[PP_SEEN_STORE_MAX];
    nt_list_t        l;
    pp_seen_t        seen;
    const char      *next = NULL;
    k_spinlock_key_t key;
    ssize_t          rd;

    if (settings_name_steq(name, "bondids", &next) && (next == NULL))
    {
        /* The node_id last seen at each bonded address (step R8). */
        if (len > sizeof(sbuf))
        {
            return -EINVAL;
        }
        rd = read_cb(cb_arg, sbuf, len);
        if ((rd < 0) || (pp_seen_load(&seen, sbuf, (size_t)rd) != 0))
        {
            LOG_WRN("stored bond node IDs unreadable: unknown until seen");
            return 0;
        }
        key    = k_spin_lock(&s_lock);
        s_seen = seen;
        k_spin_unlock(&s_lock, key);
        return 0;
    }
    if (!settings_name_steq(name, "nodes", &next) || (next != NULL))
    {
        return -ENOENT;
    }
    if (len > sizeof(buf))
    {
        return -EINVAL;
    }
    rd = read_cb(cb_arg, buf, len);
    if ((rd < 0) || (nt_list_load(&l, buf, (size_t)rd) != 0))
    {
        LOG_WRN("stored node list unreadable: any SISMO node");
        return 0;
    }
    key    = k_spin_lock(&s_lock);
    s_list = l;
    k_spin_unlock(&s_lock, key);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(sismo_central, CENTRAL_SETTINGS_ROOT, NULL,
                               prv_settings_set, NULL, NULL);

static void prv_log_list(const char *what)
{
    nt_list_t l;
    char      text[NT_LIST_MAX * 4U + 1U];
    size_t    o = 0U;
    uint32_t  i;

    central_get_nodes(&l);
    text[0] = '\0';
    for (i = 0U; i < (uint32_t)l.count; i++)
    {
        o += (size_t)snprintk(&text[o], sizeof(text) - o, "%s%u",
                              (i == 0U) ? "" : ",", (unsigned int)l.id[i]);
    }
    LOG_INF("%s: %s", what, (l.count == 0U) ? "any SISMO node" : text);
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
            ad->name_len = MIN((size_t)data->data_len, sizeof(ad->name));
            (void)memcpy(ad->name, data->data, ad->name_len);
        }
        return false;   /* name found: stop parsing */
    }
    return true;
}

/* Slot use, under s_lock. */
static bool prv_setup_busy_locked(void)
{
    uint32_t i;
    bool     busy = false;

    for (i = 0U; (i < NT_SLOTS) && !busy; i++)
    {
        busy = (s_links[i].state == LINK_CONNECTING) ||
               (s_links[i].state == LINK_SETUP);
    }
    return busy;
}

static uint32_t prv_linked_count_locked(void)
{
    uint32_t i;
    uint32_t n = 0U;

    for (i = 0U; i < NT_SLOTS; i++)
    {
        if (s_links[i].state != LINK_IDLE)
        {
            n++;
        }
    }
    return n;
}

static central_link_t *prv_link_by_id_locked(uint8_t node_id)
{
    central_link_t *l = NULL;
    uint32_t        i;

    for (i = 0U; (i < NT_SLOTS) && (l == NULL); i++)
    {
        if ((s_links[i].state != LINK_IDLE) &&
            (s_links[i].node_id == node_id))
        {
            l = &s_links[i];
        }
    }
    return l;
}

static central_link_t *prv_free_slot_locked(void)
{
    central_link_t *l = NULL;
    uint32_t        i;

    for (i = 0U; (i < NT_SLOTS) && (l == NULL); i++)
    {
        if (s_links[i].state == LINK_IDLE)
        {
            l = &s_links[i];
        }
    }
    return l;
}

/* A node the list allows is missing, and a slot is free. */
static bool prv_node_missing_locked(void)
{
    uint32_t n = prv_linked_count_locked();
    uint32_t i;
    bool     missing = false;

    if (n >= NT_SLOTS)
    {
        return false;
    }
    if (s_list.count == 0U)
    {
        return true;
    }
    for (i = 0U; (i < (uint32_t)s_list.count) && !missing; i++)
    {
        missing = (prv_link_by_id_locked(s_list.id[i]) == NULL);
    }
    return missing;
}

static bool prv_rscan_active(void)
{
    return (s_rscan_until_ms != 0) && (k_uptime_get() < s_rscan_until_ms);
}

static void prv_connect(central_link_t *l, const bt_addr_le_t *addr,
                        const central_ad_t *ad, int8_t rssi,
                        const char *addr_str)
{
    static const struct bt_le_conn_param param =
        BT_LE_CONN_PARAM_INIT(NT_ITV_IDLE_MIN, NT_ITV_IDLE_MAX,
                              CENTRAL_LATENCY, CENTRAL_TIMEOUT);
    struct bt_conn  *conn = NULL;
    k_spinlock_key_t key;
    int              rc;

    rc = bt_le_scan_stop();
    if ((rc != 0) && (rc != -EALREADY))
    {
        LOG_WRN("scan stop failed (%d)", rc);
        return;
    }
    s_scan_on = false;

    key = k_spin_lock(&s_lock);
    l->state   = LINK_CONNECTING;
    l->node_id = ad->node_id;
    l->wheel   = 0U;
    l->slowed  = false;
    l->rssi    = rssi;
    l->beacon_seq = 0U;
    l->beacon_on  = false;
    l->secured    = false;
    l->security   = CENTRAL_SEC_NONE;
    l->sec_err    = 0U;
    bt_addr_le_copy(&l->addr, addr);
    (void)memset(&l->stats, 0, sizeof(l->stats));
    l->stats.node_id = ad->node_id;
    nt_dup_forget(&s_dups, addr->a.val, (addr->type == BT_ADDR_LE_PUBLIC) ?
                  0U : 1U);
    k_spin_unlock(&s_lock, key);
    LOG_INF("found SISMO-%u at %s, RSSI %d dBm: connecting (slot %u)",
            (unsigned int)ad->node_id, addr_str, (int)rssi,
            (unsigned int)l->slot);

    rc = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, &param, &conn);
    key = k_spin_lock(&s_lock);
    if (rc == 0)
    {
        l->conn = conn;   /* keeps the reference bt_conn_le_create gave */
    }
    else
    {
        l->state = LINK_IDLE;
    }
    k_spin_unlock(&s_lock, key);
    if (rc != 0)
    {
        LOG_WRN("connection create failed (%d)", rc);
        prv_scan_kick();
    }
}

static void prv_device_found(const bt_addr_le_t *addr, int8_t rssi,
                             uint8_t adv_type, struct net_buf_simple *buf)
{
    central_ad_t          ad;
    central_scan_result_t res;
    central_link_t       *linked;
    central_link_t       *slot = NULL;
    char                  addr_str[BT_ADDR_LE_STR_LEN];
    uint8_t               atype = (addr->type == BT_ADDR_LE_PUBLIC) ? 0U :
                                                                      1U;
    uint8_t               flags = 0U;
    k_spinlock_key_t      key;
    bool                  allowed;

    if (adv_type != BT_GAP_ADV_TYPE_ADV_IND)
    {
        return;   /* the node advertises connectable, undirected */
    }
    (void)memset(&ad, 0, sizeof(ad));
    bt_data_parse(buf, prv_ad_parse, &ad);
    if (!ad.is_sismo)
    {
        return;
    }

    key     = k_spin_lock(&s_lock);
    linked  = (ad.node_id != 0U) ? prv_link_by_id_locked(ad.node_id) : NULL;
    allowed = nt_list_allows(&s_list, ad.node_id);
    if ((s_list.count > 0U) && allowed)
    {
        flags |= RELAY_SCAN_F_LISTED;
    }
    if (linked != NULL)
    {
        if (bt_addr_le_eq(&linked->addr, addr))
        {
            flags |= RELAY_SCAN_F_CONNECTED;
        }
        else
        {
            flags |= RELAY_SCAN_F_DUPLICATE;
            nt_dup_seen(&s_dups, ad.node_id, addr->a.val, atype,
                        k_uptime_get_32());
        }
    }
    /* A node refused in the last 60 s is not tried again yet (R8). */
    if ((linked == NULL) && allowed && (s_dl_node == 0U) &&
        !prv_setup_busy_locked() &&
        !pp_blocked(&s_backoff, addr->a.val, atype, k_uptime_get_32()))
    {
        slot = prv_free_slot_locked();
    }
    k_spin_unlock(&s_lock, key);

    if (prv_rscan_active() && nt_seen_first(&s_rscan_seen, addr->a.val,
                                            atype) &&
        (s_cb != NULL) && (s_cb->scan_result != NULL))
    {
        (void)memcpy(res.bt_addr, addr->a.val, sizeof(res.bt_addr));
        res.bt_addr_type = atype;
        res.rssi_dbm     = rssi;
        res.node_id      = ad.node_id;
        res.flags        = flags;
        res.name         = ad.name;
        res.name_len     = ad.name_len;
        s_cb->scan_result(&res);
    }

    bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
    if (ad.node_id == 0U)
    {
        if (nt_seen_first(&s_warned, addr->a.val, atype))
        {
            /* RP-4: never connected. */
            LOG_WRN("%s advertises as SISMO (node_id 0): not connected, "
                    "set its node ID first", addr_str);
        }
        return;
    }
    if (((flags & RELAY_SCAN_F_DUPLICATE) != 0U) &&
        nt_seen_first(&s_warned, addr->a.val, atype))
    {
        LOG_WRN("%s advertises as SISMO-%u, already connected at another "
                "address: duplicate, not connected", addr_str,
                (unsigned int)ad.node_id);
    }
    if (slot != NULL)
    {
        prv_connect(slot, addr, &ad, rssi, addr_str);
    }
}

/* Start, stop or retune scanning to what the state asks for. */
static void prv_scan_work(struct k_work *work)
{
    const struct bt_le_scan_param *p;
    k_spinlock_key_t               key;
    bool                           rscan = prv_rscan_active();
    bool                           busy;
    bool                           missing;
    bool                           want;
    bool                           fast;
    int                            rc;

    (void)work;
    key     = k_spin_lock(&s_lock);
    busy    = prv_setup_busy_locked();
    missing = prv_node_missing_locked();
    fast    = rscan || (prv_linked_count_locked() == 0U);
    k_spin_unlock(&s_lock, key);
    want = !busy && !s_stopped &&
           (rscan || (missing && (s_dl_node == 0U)));

    if ((s_rscan_until_ms != 0) && !rscan)
    {
        s_rscan_until_ms = 0;
        LOG_INF("R_SCAN ended");
    }
    if (s_scan_on && (!want || (fast != s_scan_is_fast)))
    {
        rc = bt_le_scan_stop();
        if ((rc != 0) && (rc != -EALREADY))
        {
            LOG_WRN("scan stop failed (%d)", rc);
        }
        s_scan_on = false;
    }
    if (want && !s_scan_on)
    {
        p  = fast ? &s_scan_fast : &s_scan_slow;
        rc = bt_le_scan_start(p, prv_device_found);
        if ((rc != 0) && (rc != -EALREADY))
        {
            LOG_ERR("scan start failed (%d)", rc);
        }
        else
        {
            s_scan_on      = true;
            s_scan_is_fast = fast;
            nt_seen_reset(&s_warned);
            LOG_INF("scanning for SISMO nodes (%s)", fast ? "fast" : "slow");
        }
    }
    if (rscan)
    {
        /* Come back when R_SCAN ends. */
        (void)k_work_reschedule(&s_scan_work,
                                K_TIMEOUT_ABS_MS(s_rscan_until_ms));
    }
}

/* ---- The receiver's own requests --------------------------------------- */

/*
 * Warn on the log if the node's wheel is unset, or if another ready node is
 * set to the same wheel (a node configured wrong; both stay connected).
 */
static void prv_check_wheel(const central_link_t *l)
{
    nt_wheel_t       others[NT_SLOTS];
    size_t           n = 0U;
    size_t           i;
    uint8_t          clash;
    k_spinlock_key_t key = k_spin_lock(&s_lock);

    for (i = 0U; i < NT_SLOTS; i++)
    {
        if ((&s_links[i] != l) && (s_links[i].state == LINK_READY))
        {
            others[n].node_id = s_links[i].node_id;
            others[n].wheel   = s_links[i].wheel;
            n++;
        }
    }
    k_spin_unlock(&s_lock, key);

    if ((l->wheel == 0U) || (l->wheel > NT_WHEEL_MAX))
    {
        LOG_WRN("node %u: wheel not set (%u)", (unsigned int)l->node_id,
                (unsigned int)l->wheel);
        return;
    }
    clash = nt_wheel_clash(others, n, l->node_id, l->wheel);
    if (clash != 0U)
    {
        LOG_WRN("node %u and node %u are both set to wheel %u",
                (unsigned int)l->node_id, (unsigned int)clash,
                (unsigned int)l->wheel);
    }
}

static void prv_announce(central_link_t *l)
{
    LOG_INF("node %u ready in slot %u, wheel %u, sync_state %u",
            (unsigned int)l->node_id, (unsigned int)l->slot,
            (unsigned int)l->wheel, (unsigned int)l->sync_state);
    prv_check_wheel(l);
    if ((s_cb != NULL) && (s_cb->link != NULL))
    {
        s_cb->link(l->node_id, l->slot, true, 0U, l->wheel, l->sync_state,
                   l->security, PP_ERR_NONE);
    }
}

/*
 * Next own request. Set-up: the next in order, then announce the link and
 * start the polls. Polls: the other of the two, CENTRAL_POLL_MS later.
 */
static void prv_own_next(central_link_t *l)
{
    k_spinlock_key_t key = k_spin_lock(&s_lock);
    bool             announce = false;
    int32_t          delay_ms = 0;

    l->own_pending = false;
    if (l->polling)
    {
        l->own_step = (l->own_step == CENTRAL_POLL_FIRST) ?
                      (uint8_t)(CENTRAL_POLL_FIRST + 1U) :
                      (uint8_t)CENTRAL_POLL_FIRST;
        /* A refresh asked for (central_time_refresh): GET_TIME at once,
         * chosen in prv_own_work. */
        delay_ms = l->time_asap ? 0 : CENTRAL_POLL_MS;
    }
    else
    {
        l->own_step++;
        if (l->own_step >= CENTRAL_OWN_COUNT)
        {
            announce    = true;
            l->polling  = true;
            l->own_step = (uint8_t)CENTRAL_POLL_FIRST;
            delay_ms    = CENTRAL_POLL_MS +
                          ((int32_t)l->slot * CENTRAL_POLL_STAGGER_MS);
        }
    }
    k_spin_unlock(&s_lock, key);
    if (announce)
    {
        prv_announce(l);
        (void)k_work_reschedule(&l->beacon_work,
                                K_MSEC(bc_delay_ms(k_uptime_get(), l->slot)));
    }
    (void)k_work_reschedule(&l->own_work, K_MSEC(delay_ms));
}

/* A node said whether it records: tell the clock if "any" changed. */
static void prv_rec_seen(const central_link_t *l, bool recording)
{
    k_spinlock_key_t key = k_spin_lock(&s_lock);
    bool             changed = nt_rec_set(&s_rec, l->node_id, recording);
    bool             any     = nt_rec_any(&s_rec);

    k_spin_unlock(&s_lock, key);
    if (changed)
    {
        LOG_INF("node %u %s recording", (unsigned int)l->node_id,
                recording ? "is" : "is not");
        ts_set_recording(any);
    }
}

static void prv_own_work(struct k_work *work)
{
    struct k_work_delayable *dw = k_work_delayable_from_work(work);
    central_link_t          *l  = CONTAINER_OF(dw, central_link_t, own_work);
    uint8_t                  frame[CENTRAL_REQ_MAX];
    size_t                   len  = 0U;
    struct bt_conn          *conn = prv_link_conn(l);
    k_spinlock_key_t         key;
    bool                     give_up = false;
    uint8_t                  id;
    uint8_t                  seq;
    int                      rc;

    if ((conn == NULL) || (l->own_step >= CENTRAL_OWN_COUNT))
    {
        if (conn != NULL)
        {
            bt_conn_unref(conn);
        }
        return;
    }
    key = k_spin_lock(&s_lock);
    if (l->polling && l->time_asap && !l->own_pending)
    {
        l->own_step  = (uint8_t)(CENTRAL_POLL_FIRST + 1U);   /* GET_TIME */
        l->time_asap = false;
    }
    id = s_own_ids[l->own_step];
    k_spin_unlock(&s_lock, key);

    /* First try: a seq the host has no request with this id in flight
     * with (relay_protocol.md 4.1). Asked outside the lock: the hook
     * locks. */
    seq = l->next_seq;
    if (!l->own_pending)
    {
        while ((s_cb != NULL) && (s_cb->seq_busy != NULL) &&
               s_cb->seq_busy(l->node_id, id, seq))
        {
            seq++;
        }
        l->next_seq = seq + 1U;
    }
    key = k_spin_lock(&s_lock);
    if (!l->own_pending)
    {
        l->own_pending = true;
        l->own_tries   = 0U;
        l->own_seq     = seq;
    }
    else if (l->own_tries >= CENTRAL_REQ_TRIES)
    {
        give_up = true;
    }
    else
    {
        /* retry: same seq, the node answers a repeat from its copy */
    }
    l->own_tries++;
    seq = l->own_seq;
    k_spin_unlock(&s_lock, key);

    if (give_up)
    {
        LOG_ERR("node %u: no answer to request 0x%02x after %u tries",
                (unsigned int)l->node_id, (unsigned int)id,
                (unsigned int)CENTRAL_REQ_TRIES);
        bt_conn_unref(conn);
        prv_own_next(l);
        return;
    }
    if (proto_frame_build_request(frame, sizeof(frame), id, seq, NULL, 0U,
                                  &len) != PROTO_FRAME_OK)
    {
        LOG_ERR("request 0x%02x build failed", (unsigned int)id);
        bt_conn_unref(conn);
        return;
    }
    rc = bt_gatt_write_without_response(conn, l->cmd_handle, frame,
                                        (uint16_t)len, false);
    bt_conn_unref(conn);
    if (rc != 0)
    {
        LOG_WRN("node %u: request 0x%02x write failed (%d)",
                (unsigned int)l->node_id, (unsigned int)id, rc);
    }
    (void)k_work_reschedule(&l->own_work, K_MSEC(CENTRAL_REQ_TIMEOUT_MS));
}

/*
 * SYNC_BEACON (timesync.md sections 6 and 7): the newest anchor of the
 * link, on the receiver's UTC clock, while the clock sends beacons. Write
 * without response; no answer (P-6). Skipped, and counted, when the
 * newest anchor is older than BC_MAX_AGE_US.
 */
static void prv_beacon_work(struct k_work *work)
{
    struct k_work_delayable *dw = k_work_delayable_from_work(work);
    central_link_t          *l  = CONTAINER_OF(dw, central_link_t,
                                               beacon_work);
    struct bt_conn          *conn = prv_link_conn(l);
    bc_beacon_t              b    = { 0 };
    uint8_t                  pl[BC_PAYLOAD_LEN];
    uint8_t                  frame[CENTRAL_REQ_MAX];
    size_t                   len = 0U;
    int64_t                  t_anchor = 0;
    int64_t                  age = 0;
    uint16_t                 ev  = 0U;
    k_spinlock_key_t         key;
    bool                     have;
    bool                     on;
    bool                     sent = false;
    bool                     stale = false;
    int                      rc = 0;

    if (conn == NULL)
    {
        return;   /* link gone: not rescheduled */
    }
    have = anchor_last(bt_conn_index(conn), &ev, &t_anchor);
    if (have)
    {
        age = ts_local_us() - t_anchor;
    }
    on = ts_beacon(t_anchor, &b.central_time_us, &b.epoch, &b.flags);
    if (on && (!have || !bc_fresh(age)))
    {
        stale = true;
    }
    else if (on)
    {
        b.beacon_seq    = l->beacon_seq;
        b.event_counter = ev;
        b.boot_id       = s_boot_id;
        bc_pack(&b, pl);
        if (proto_frame_build_request(frame, sizeof(frame),
                                      (uint8_t)PROTO_CMD_SYNC_BEACON,
                                      (uint8_t)b.beacon_seq, pl,
                                      BC_PAYLOAD_LEN, &len) == PROTO_FRAME_OK)
        {
            rc   = bt_gatt_write_without_response(conn, l->cmd_handle, frame,
                                                  (uint16_t)len, false);
            sent = (rc == 0);
        }
    }
    else
    {
        /* clock not locked (or stepped): no beacons */
    }
    bt_conn_unref(conn);

    key = k_spin_lock(&s_lock);
    if (sent)
    {
        l->beacon_seq++;
        l->stats.beacons++;
    }
    else if (on)
    {
        l->stats.beacon_skips++;
    }
    else
    {
        /* nothing to count */
    }
    k_spin_unlock(&s_lock, key);

    if (sent != l->beacon_on)
    {
        const char *why = "on";

        if (!on)
        {
            why = "off (clock not locked)";
        }
        else if (stale)
        {
            why = "skipped (no recent anchor)";
        }
        else if (!sent)
        {
            why = "skipped (write failed)";
        }
        else
        {
            /* on */
        }
        LOG_INF("node %u: beacons %s", (unsigned int)l->node_id, why);
        l->beacon_on = sent;
    }
    if (on && !stale && !sent)
    {
        LOG_WRN("node %u: SYNC_BEACON write failed (%d)",
                (unsigned int)l->node_id, rc);
    }
    if (IS_ENABLED(CONFIG_SISMO_ANCHOR_SPIKE_LOG) && sent)
    {
        LOG_INF("BC node %u seq %u ev %u utc %lld age %lld epoch %u "
                "flags 0x%02x", (unsigned int)l->node_id,
                (unsigned int)b.beacon_seq, (unsigned int)ev,
                (long long)b.central_time_us, (long long)age,
                (unsigned int)b.epoch, (unsigned int)b.flags);
    }
    (void)k_work_reschedule(&l->beacon_work,
                            K_MSEC(bc_delay_ms(k_uptime_get(), l->slot)));
}

/* GET_TIME answer: keep sync_state; once announced, a change is announced
 * again (R_NODE_STATE, RP-14). */
static void prv_own_time(central_link_t *l, const proto_frame_t *f)
{
    int64_t          node_us = 0;
    uint8_t          ss      = NT_SYNC_UNKNOWN;
    uint8_t          was;
    bool             tell;
    k_spinlock_key_t key;

    if (!nt_parse_get_time(f->payload, f->payload_len, &node_us, &ss))
    {
        LOG_WRN("node %u: GET_TIME payload %u bytes",
                (unsigned int)l->node_id, (unsigned int)f->payload_len);
        return;
    }
    key           = k_spin_lock(&s_lock);
    was           = l->sync_state;
    l->sync_state = ss;
    l->time_answers++;
    tell          = l->polling && (was != ss);
    k_spin_unlock(&s_lock, key);
    LOG_DBG("node %u: time %lld us, sync_state %u", (unsigned int)l->node_id,
            (long long)node_us, (unsigned int)ss);
    if (tell)
    {
        LOG_INF("node %u: sync_state %u -> %u", (unsigned int)l->node_id,
                (unsigned int)was, (unsigned int)ss);
        if ((s_cb != NULL) && (s_cb->link != NULL))
        {
            s_cb->link(l->node_id, l->slot, true, 0U, l->wheel, ss,
                       l->security, PP_ERR_NONE);
        }
    }
}

static void prv_own_answer(central_link_t *l, const proto_frame_t *f)
{
    node_version_t   ver;
    k_spinlock_key_t key;
    bool             rec;

    if ((f->id == (uint8_t)PROTO_CMD_REC_STATUS) &&
        nt_rec_from_response(f->id, f->status, f->payload, f->payload_len,
                             &rec))
    {
        prv_rec_seen(l, rec);
    }
    else if ((f->id == (uint8_t)PROTO_CMD_GET_TIME) &&
             (f->status == (uint8_t)PROTO_ST_OK))
    {
        prv_own_time(l, f);
    }
    else if (f->status != (uint8_t)PROTO_ST_OK)
    {
        LOG_WRN("node %u: request 0x%02x status 0x%02x",
                (unsigned int)l->node_id, (unsigned int)f->id,
                (unsigned int)f->status);
    }
    else if (f->id == (uint8_t)PROTO_CMD_GET_VERSION)
    {
        if (node_version_decode(f->payload, f->payload_len, &ver) != 0)
        {
            LOG_WRN("node %u: GET_VERSION payload %u bytes, expected %u",
                    (unsigned int)l->node_id, (unsigned int)f->payload_len,
                    (unsigned int)NODE_VERSION_PAYLOAD_LEN);
        }
        else
        {
            key          = k_spin_lock(&s_lock);
            l->proto_ver = ver.protocol_version;
            k_spin_unlock(&s_lock, key);
            LOG_INF("node %u: firmware %u.%u.%u-%s (%s), protocol %u, "
                    "max frame %u bytes", (unsigned int)l->node_id,
                    (unsigned int)ver.major, (unsigned int)ver.minor,
                    (unsigned int)ver.patch, ver.extra, ver.git_hash,
                    (unsigned int)ver.protocol_version,
                    (unsigned int)ver.max_frame_len);
        }
    }
    else if (f->id != (uint8_t)PROTO_CMD_GET_IDENTITY)
    {
        LOG_WRN("node %u: answer 0x%02x OK but not understood (%u bytes)",
                (unsigned int)l->node_id, (unsigned int)f->id,
                (unsigned int)f->payload_len);
    }
    else if (f->payload_len == CENTRAL_IDENTITY_LEN)
    {
        if (f->payload[0] != l->node_id)
        {
            LOG_WRN("node %u: GET_IDENTITY says node %u",
                    (unsigned int)l->node_id, (unsigned int)f->payload[0]);
        }
        key      = k_spin_lock(&s_lock);
        l->wheel = f->payload[1];
        k_spin_unlock(&s_lock, key);
    }
    else
    {
        LOG_WRN("node %u: GET_IDENTITY payload %u bytes",
                (unsigned int)l->node_id, (unsigned int)f->payload_len);
    }
}

/* ---- Notifications and subscriptions ----------------------------------- */

static void prv_on_response(central_link_t *l, const uint8_t *data,
                            uint16_t length)
{
    proto_frame_t    f;
    k_spinlock_key_t key;
    bool             mine;

    if (proto_frame_parse_response(data, length, &f) != PROTO_FRAME_OK)
    {
        key = k_spin_lock(&s_lock);
        l->stats.bad_frames++;
        k_spin_unlock(&s_lock, key);
        LOG_WRN("node %u: bad response frame (%u bytes)",
                (unsigned int)l->node_id, (unsigned int)length);
        return;
    }

    key  = k_spin_lock(&s_lock);
    mine = l->own_pending && (l->own_step < CENTRAL_OWN_COUNT) &&
           (f.id == s_own_ids[l->own_step]) && (f.seq == l->own_seq);
    if (mine)
    {
        l->own_pending = false;
    }
    k_spin_unlock(&s_lock, key);

    if (!mine)
    {
        bool rec;

        /* A host REC_* answer also tells whether the node records
         * (relay_protocol.md 7): seen at once, before the next poll. */
        if (nt_rec_from_response(f.id, f.status, f.payload, f.payload_len,
                                 &rec))
        {
            prv_rec_seen(l, rec);
        }
        /* A host request's answer: to the relay, unchanged. */
        if ((s_cb != NULL) && (s_cb->frame != NULL))
        {
            s_cb->frame(l->node_id, CENTRAL_CH_RESPONSE, data, length);
        }
        return;
    }
    (void)k_work_cancel_delayable(&l->own_work);
    prv_own_answer(l, &f);
    prv_own_next(l);
}

/* The link and channel a subscription belongs to. */
static central_link_t *prv_link_by_sub(
    const struct bt_gatt_subscribe_params *p, central_ch_t *ch)
{
    central_link_t *l = NULL;
    uint32_t        i;

    for (i = 0U; (i < NT_SLOTS) && (l == NULL); i++)
    {
        if ((p >= &s_links[i].sub[0]) &&
            (p < &s_links[i].sub[CENTRAL_CH_COUNT]))
        {
            l   = &s_links[i];
            *ch = (central_ch_t)(p - &s_links[i].sub[0]);
        }
    }
    return l;
}

static uint8_t prv_notify(struct bt_conn *conn,
                          struct bt_gatt_subscribe_params *params,
                          const void *data, uint16_t length)
{
    const uint8_t   *frame = (const uint8_t *)data;
    central_ch_t     ch    = CENTRAL_CH_COUNT;
    central_link_t  *l     = prv_link_by_sub(params, &ch);
    k_spinlock_key_t key;
    uint8_t          gap;

    (void)conn;
    if (data == NULL)
    {
        params->value_handle = 0U;   /* unsubscribed (link lost) */
        return BT_GATT_ITER_STOP;
    }
    if (l == NULL)
    {
        return BT_GATT_ITER_CONTINUE;
    }
    if (length < CENTRAL_FRAME_MIN)
    {
        key = k_spin_lock(&s_lock);
        l->stats.bad_frames++;
        k_spin_unlock(&s_lock, key);
        return BT_GATT_ITER_CONTINUE;
    }

    if (ch == CENTRAL_CH_RESPONSE)
    {
        key = k_spin_lock(&s_lock);
        l->stats.responses++;
        k_spin_unlock(&s_lock, key);
        prv_on_response(l, frame, length);
        return BT_GATT_ITER_CONTINUE;
    }

    /* Events: count them, and the seq gaps of each stream, then forward
     * them unchanged. The CRC is not checked here: the host checks it. */
    key = k_spin_lock(&s_lock);
    if (l->ev_seq_valid[ch])
    {
        gap = (uint8_t)(frame[3] - l->ev_seq[ch] - 1U);
        if ((ch == CENTRAL_CH_PREVIEW) && (gap != 0U))
        {
            l->stats.preview_gaps += (uint32_t)gap;
        }
    }
    l->ev_seq[ch]       = frame[3];
    l->ev_seq_valid[ch] = true;
    if (ch == CENTRAL_CH_PREVIEW)
    {
        l->stats.preview_events++;
        l->stats.preview_bytes += (uint32_t)length;
    }
    else
    {
        l->stats.bulk_events++;
        l->stats.bulk_bytes += (uint32_t)length;
    }
    k_spin_unlock(&s_lock, key);
    if ((s_cb != NULL) && (s_cb->frame != NULL))
    {
        s_cb->frame(l->node_id, ch, frame, length);
    }
    return BT_GATT_ITER_CONTINUE;
}

static void prv_subscribed(struct bt_conn *conn, uint8_t err,
                           struct bt_gatt_subscribe_params *params)
{
    central_ch_t     ch = CENTRAL_CH_COUNT;
    central_link_t  *l  = prv_link_by_sub(params, &ch);
    k_spinlock_key_t key;

    if (l == NULL)
    {
        return;
    }
    if (err != 0U)
    {
        LOG_ERR("subscribe failed (ATT 0x%02x)", (unsigned int)err);
        prv_disconnect(l, conn, "subscribe failed");
        return;
    }
    if (params->value == 0U)
    {
        return;   /* unsubscribe confirmed */
    }
    l->subscribed++;
    LOG_INF("node %u: %s notifications on", (unsigned int)l->node_id,
            s_ch_name[ch]);
    if (l->subscribed == (uint8_t)CENTRAL_CH_COUNT)
    {
        key = k_spin_lock(&s_lock);
        l->state       = LINK_READY;
        l->stats.ready = true;
        l->own_step    = 0U;
        l->own_pending = false;
        l->polling     = false;
        l->sync_state  = NT_SYNC_UNKNOWN;
        l->time_asap   = false;
        l->proto_ver   = 0U;
        k_spin_unlock(&s_lock, key);
        prv_log_link(l, conn);
        prv_ensure_2m(l, conn);
        if ((s_dl_node != 0U) && (s_dl_node != l->node_id))
        {
            uint16_t lo;
            uint16_t hi;

            nt_interval_for(s_dl_node, &lo, &hi);
            prv_param_update(l, conn, lo, hi);
            l->slowed = true;
        }
        (void)k_work_reschedule(&l->own_work, K_NO_WAIT);
        prv_scan_kick();   /* set-up done: look for the next node */
    }
}

static int prv_subscribe(central_link_t *l, struct bt_conn *conn,
                         central_ch_t ch, uint16_t value_handle,
                         uint16_t ccc_handle)
{
    struct bt_gatt_subscribe_params *p = &l->sub[ch];

    (void)memset(p, 0, sizeof(*p));
    p->notify       = prv_notify;
    p->subscribe    = prv_subscribed;
    p->value_handle = value_handle;
    p->ccc_handle   = ccc_handle;
    p->value        = BT_GATT_CCC_NOTIFY;
    /* Step R8: with a bond, Zephyr would keep the subscription after the
     * link ends and write the CCC again on its own at the next connection.
     * Volatile: it ends with the link, and each set-up subscribes, as
     * before bonding. */
    atomic_set_bit(p->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);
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
    central_link_t *l    = (central_link_t *)context;
    struct bt_conn *conn = bt_gatt_dm_conn_get(dm);
    uint16_t        value[CENTRAL_CH_COUNT];
    uint16_t        ccc[CENTRAL_CH_COUNT];
    uint16_t        cmd = 0U;
    int             rc;
    uint32_t        i;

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
        prv_disconnect(l, conn, "service incomplete");
        return;
    }

    l->cmd_handle = cmd;
    l->subscribed = 0U;
    LOG_INF("node %u: SISMO service found (Command handle 0x%04x)",
            (unsigned int)l->node_id, (unsigned int)cmd);
    for (i = 0U; i < (uint32_t)CENTRAL_CH_COUNT; i++)
    {
        rc = prv_subscribe(l, conn, (central_ch_t)i, value[i], ccc[i]);
        if (rc != 0)
        {
            LOG_ERR("subscribe %s failed (%d)", s_ch_name[i], rc);
            prv_disconnect(l, conn, "subscribe failed");
            return;
        }
    }
}

static void prv_dm_not_found(struct bt_conn *conn, void *context)
{
    prv_disconnect((central_link_t *)context, conn, "no SISMO service");
}

static void prv_dm_error(struct bt_conn *conn, int err, void *context)
{
    LOG_ERR("discovery failed (%d)", err);
    prv_disconnect((central_link_t *)context, conn, "discovery failed");
}

static const struct bt_gatt_dm_cb s_dm_cb = {
    .completed         = prv_dm_completed,
    .service_not_found = prv_dm_not_found,
    .error_found       = prv_dm_error,
};

static void prv_discover(central_link_t *l, struct bt_conn *conn)
{
    int rc = bt_gatt_dm_start(conn, &s_uuid_svc.uuid, &s_dm_cb, l);

    if (rc != 0)
    {
        LOG_ERR("discovery start failed (%d)", rc);
        prv_disconnect(l, conn, "discovery start failed");
    }
}

static void prv_mtu_done(struct bt_conn *conn, uint8_t err,
                         struct bt_gatt_exchange_params *params)
{
    central_link_t *l   = CONTAINER_OF(params, central_link_t, mtu_params);
    uint16_t        mtu = bt_gatt_get_mtu(conn);

    if (err != 0U)
    {
        /* Most often the link is gone (MTU 0): its end tells why. */
        LOG_WRN("node %u: ATT MTU exchange failed (0x%02x), MTU %u",
                (unsigned int)l->node_id, (unsigned int)err,
                (unsigned int)mtu);
        if (mtu < CENTRAL_ATT_MIN_MTU)
        {
            return;
        }
    }
    else
    {
        LOG_INF("node %u: ATT MTU %u (max frame %u)", (unsigned int)l->node_id,
                (unsigned int)mtu, (unsigned int)(mtu - 3U));
    }
    prv_discover(l, conn);
}

/* ---- Connection callbacks ---------------------------------------------- */

static void prv_connected(struct bt_conn *conn, uint8_t err)
{
    central_link_t  *l = prv_link_by_conn(conn);
    k_spinlock_key_t key;
    int              rc;

    if (l == NULL)
    {
        return;
    }
    if (err != 0U)
    {
        LOG_WRN("connection to node %u failed (0x%02x)",
                (unsigned int)l->node_id, (unsigned int)err);
        key = k_spin_lock(&s_lock);
        l->conn  = NULL;
        l->state = LINK_IDLE;
        /* 0x3E here too: the node never answered (R8 back-off). */
        if (pp_on_link_end(false, 0U, err, NULL) == PP_ACT_BACKOFF)
        {
            pp_refuse(&s_backoff, l->node_id, l->addr.a.val,
                      (l->addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U,
                      PP_ERR_NO_CONN, k_uptime_get_32());
        }
        k_spin_unlock(&s_lock, key);
        bt_conn_unref(conn);   /* scanning resumes when it is recycled */
        return;
    }

    key = k_spin_lock(&s_lock);
    l->state = LINK_SETUP;
    s_connects++;
    k_spin_unlock(&s_lock, key);
    (void)memset(l->ev_seq_valid, 0, sizeof(l->ev_seq_valid));
    LOG_INF("connected to node %u (slot %u)%s", (unsigned int)l->node_id,
            (unsigned int)l->slot,
            bt_le_bond_exists(BT_ID_DEFAULT, &l->addr) ? ", bonded" : "");

    /* Step R8: security first; the set-up goes on in prv_security(). */
    rc = bt_conn_set_security(conn, BT_SECURITY_L2);
    if (rc != 0)
    {
        LOG_ERR("security request failed (%d)", rc);
        prv_disconnect(l, conn, "security request failed");
    }
}

/* Encrypted: the rest of the set-up, as before bonding. */
static void prv_setup_link(central_link_t *l, struct bt_conn *conn)
{
    int rc;

    /* No PHY request here: the node asks for 2M on connection, and two
     * requests at once collide (HCI 0x3A, controller busy, seen in R3).
     * prv_ensure_2m() asks once the link is ready if it is not on 2M. */
    rc = bt_conn_le_data_len_update(conn, BT_LE_DATA_LEN_PARAM_MAX);
    if (rc != 0)
    {
        LOG_WRN("data length request failed (%d)", rc);
    }
    l->mtu_params.func = prv_mtu_done;
    rc = bt_gatt_exchange_mtu(conn, &l->mtu_params);
    if (rc == -EALREADY)
    {
        /* Step R8: while security ran, the node's own MTU exchange (it
         * asks on connection) finished: the MTU is set already. */
        LOG_INF("node %u: ATT MTU %u (exchanged by the node)",
                (unsigned int)l->node_id, (unsigned int)bt_gatt_get_mtu(conn));
        prv_discover(l, conn);
    }
    else if (rc != 0)
    {
        LOG_ERR("ATT MTU exchange start failed (%d)", rc);
        prv_disconnect(l, conn, "MTU exchange failed");
    }
}

static void prv_count_bond(const struct bt_bond_info *info, void *user_data)
{
    (void)info;
    (*(uint32_t *)user_data)++;
}

static uint32_t prv_bond_count(void)
{
    uint32_t n = 0U;

    bt_foreach_bond(BT_ID_DEFAULT, prv_count_bond, &n);
    return n;
}

static void prv_security(struct bt_conn *conn, bt_security_t level,
                         enum bt_security_err err)
{
    central_link_t  *l = prv_link_by_conn(conn);
    k_spinlock_key_t key;
    uint8_t          atype;
    bool             first;
    bool             bonded;
    bool             save;

    if (l == NULL)
    {
        return;
    }
    if (err != BT_SECURITY_ERR_SUCCESS)
    {
        key = k_spin_lock(&s_lock);
        if (!l->secured)
        {
            l->sec_err = (uint8_t)err;
        }
        k_spin_unlock(&s_lock, key);
        LOG_WRN("node %u: security failed (%d, level %d)",
                (unsigned int)l->node_id, (int)err, (int)level);
        if (err == BT_SECURITY_ERR_PIN_OR_KEY_MISSING)
        {
            /* The node dropped its bond with the receiver: drop ours too
             * (system workqueue, before the node is found again), then
             * pair at the next connection, if the node's window is open. */
            key = k_spin_lock(&s_lock);
            bt_addr_le_copy(&s_unpair_addr, &l->addr);
            s_unpair_due = true;
            k_spin_unlock(&s_lock, key);
            (void)k_work_submit(&s_unpair_work);
            prv_disconnect(l, conn, "key missing");
            return;
        }
        if (prv_bond_count() >= (uint32_t)CONFIG_BT_MAX_PAIRED)
        {
            LOG_WRN("receiver bond table full (%u): R_UNPAIR one",
                    (unsigned int)CONFIG_BT_MAX_PAIRED);
        }
        prv_disconnect(l, conn, "security refused");
        return;
    }
    if (level < BT_SECURITY_L2)
    {
        return;   /* not encrypted yet */
    }
    bonded = bt_le_bond_exists(BT_ID_DEFAULT, &l->addr);
    atype  = (l->addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U;
    key    = k_spin_lock(&s_lock);
    first        = !l->secured;
    l->secured   = true;
    l->sec_err   = 0U;
    l->security  = bonded ? CENTRAL_SEC_BONDED : CENTRAL_SEC_ENCRYPTED;
    pp_clear(&s_backoff, l->addr.a.val, atype);
    save = bonded && pp_seen_note(&s_seen, l->addr.a.val, atype, l->node_id);
    k_spin_unlock(&s_lock, key);
    if (save)
    {
        (void)k_work_submit(&s_seen_work);
    }
    if (!first)
    {
        return;   /* encrypted again on a link set up already */
    }
    LOG_INF("node %u: encrypted (level %d)%s", (unsigned int)l->node_id,
            (int)level, bonded ? ", bonded" : ", not bonded");
    prv_setup_link(l, conn);
}

static void prv_disconnected(struct bt_conn *conn, uint8_t reason)
{
    central_link_t  *l = prv_link_by_conn(conn);
    k_spinlock_key_t key;
    pp_action_t      act;
    uint8_t          pair_error = PP_ERR_NONE;
    uint8_t          security;
    bool             was_ready;

    if (l == NULL)
    {
        return;
    }
    LOG_INF("node %u disconnected (slot %u, reason 0x%02x)",
            (unsigned int)l->node_id, (unsigned int)l->slot,
            (unsigned int)reason);
    (void)k_work_cancel_delayable(&l->own_work);
    (void)k_work_cancel_delayable(&l->beacon_work);
    anchor_forget(bt_conn_index(conn));
    key = k_spin_lock(&s_lock);
    /* Step R8: a refusal in the set-up backs the node off for 60 s. */
    act = pp_on_link_end(l->secured, l->sec_err, reason, &pair_error);
    if (act == PP_ACT_BACKOFF)
    {
        pp_refuse(&s_backoff, l->node_id, l->addr.a.val,
                  (l->addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U, pair_error,
                  k_uptime_get_32());
    }
    security       = l->security;
    l->secured     = false;
    l->security    = CENTRAL_SEC_NONE;
    l->sec_err     = 0U;
    was_ready      = (l->state == LINK_READY);
    l->conn        = NULL;
    l->state       = LINK_IDLE;
    l->own_pending = false;
    l->polling     = false;
    l->sync_state  = NT_SYNC_UNKNOWN;
    l->time_asap   = false;
    l->proto_ver   = 0U;
    l->stats.ready = false;
    l->subscribed  = 0U;
    k_spin_unlock(&s_lock, key);
    if (act == PP_ACT_BACKOFF)
    {
        LOG_WRN("node %u refused (pair_error 0x%02x): not tried again for "
                "%u s", (unsigned int)l->node_id, (unsigned int)pair_error,
                (unsigned int)(PP_BACKOFF_MS / 1000U));
    }
    else if (act == PP_ACT_REPAIR)
    {
        LOG_WRN("node %u lost its bond with the receiver: pairing again",
                (unsigned int)l->node_id);
    }
    else
    {
        /* an ordinary link end */
    }
    /* Down after ready, or a pairing error in the set-up (R8): told to the
     * host. */
    if ((was_ready || (pair_error != PP_ERR_NONE)) && (s_cb != NULL) &&
        (s_cb->link != NULL))
    {
        s_cb->link(l->node_id, l->slot, false, reason, l->wheel,
                   NT_SYNC_UNKNOWN, security, pair_error);
    }
    bt_conn_unref(conn);   /* scanning resumes when it is recycled */
}

static void prv_recycled(void)
{
    prv_scan_kick();
}

static bool prv_param_req(struct bt_conn *conn, struct bt_le_conn_param *p)
{
    central_link_t *l  = prv_link_by_conn(conn);
    uint8_t         id = (l != NULL) ? l->node_id : 0U;
    bool            ok = nt_accept_param_req(s_dl_node, id);

    LOG_INF("node %u asks for interval %u-%u (1.25 ms units), latency %u, "
            "timeout %u ms: %s", (unsigned int)id,
            (unsigned int)p->interval_min, (unsigned int)p->interval_max,
            (unsigned int)p->latency, (unsigned int)p->timeout * 10U,
            ok ? "accepted" : "refused, another node downloads");
    return ok;
}

static void prv_param_updated(struct bt_conn *conn, uint16_t interval,
                              uint16_t latency, uint16_t timeout)
{
    central_link_t *l = prv_link_by_conn(conn);

    LOG_INF("node %u: interval %u.%02u ms, latency %u, timeout %u ms",
            (unsigned int)((l != NULL) ? l->node_id : 0U),
            (unsigned int)((interval * 125U) / 100U),
            (unsigned int)((interval * 125U) % 100U),
            (unsigned int)latency, (unsigned int)timeout * 10U);
}

static void prv_phy_updated(struct bt_conn *conn,
                            struct bt_conn_le_phy_info *param)
{
    central_link_t *l = prv_link_by_conn(conn);

    LOG_INF("node %u: PHY tx %u rx %u (2 = 2M)",
            (unsigned int)((l != NULL) ? l->node_id : 0U),
            (unsigned int)param->tx_phy, (unsigned int)param->rx_phy);
}

static void prv_data_len_updated(struct bt_conn *conn,
                                 struct bt_conn_le_data_len_info *info)
{
    central_link_t *l = prv_link_by_conn(conn);

    LOG_INF("node %u: data length tx %u B / %u us, rx %u B / %u us",
            (unsigned int)((l != NULL) ? l->node_id : 0U),
            (unsigned int)info->tx_max_len, (unsigned int)info->tx_max_time,
            (unsigned int)info->rx_max_len, (unsigned int)info->rx_max_time);
}

/* Pairing done (step R8): the bond is stored now, so the link counts as
 * bonded, and the node_id seen at the address is kept. */
static void prv_pairing_complete(struct bt_conn *conn, bool bonded)
{
    central_link_t  *l = prv_link_by_conn(conn);
    k_spinlock_key_t key;
    bool             save = false;

    if (l == NULL)
    {
        return;
    }
    LOG_INF("node %u: paired%s", (unsigned int)l->node_id,
            bonded ? ", bond stored" : ", not bonded");
    if (bonded)
    {
        key = k_spin_lock(&s_lock);
        l->security = CENTRAL_SEC_BONDED;
        save = pp_seen_note(&s_seen, l->addr.a.val,
                            (l->addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U,
                            l->node_id);
        k_spin_unlock(&s_lock, key);
    }
    if (save)
    {
        (void)k_work_submit(&s_seen_work);
    }
}

static void prv_pairing_failed(struct bt_conn *conn,
                               enum bt_security_err reason)
{
    central_link_t *l = prv_link_by_conn(conn);

    LOG_WRN("node %u: pairing failed (%d)",
            (unsigned int)((l != NULL) ? l->node_id : 0U), (int)reason);
}

static void prv_bond_deleted(uint8_t id, const bt_addr_le_t *peer)
{
    char addr[BT_ADDR_LE_STR_LEN];

    (void)id;
    bt_addr_le_to_str(peer, addr, sizeof(addr));
    LOG_INF("bond with %s deleted", addr);
}

static struct bt_conn_auth_info_cb s_auth_info_cb = {
    .pairing_complete = prv_pairing_complete,
    .pairing_failed   = prv_pairing_failed,
    .bond_deleted     = prv_bond_deleted,
};

/* Save the node_id table (system workqueue). */
static void prv_seen_work(struct k_work *work)
{
    uint8_t          buf[PP_SEEN_STORE_MAX];
    size_t           n;
    k_spinlock_key_t key;
    int              rc;

    (void)work;
    key = k_spin_lock(&s_lock);
    n   = pp_seen_store(&s_seen, buf, sizeof(buf));
    k_spin_unlock(&s_lock, key);
    rc = settings_save_one(CENTRAL_SETTINGS_BONDS, buf, n);
    if (rc != 0)
    {
        LOG_WRN("bond node IDs not saved (%d)", rc);
    }
}

/* Key missing (system workqueue): delete the receiver's bond; bt_unpair
 * closes the link if it is still up. */
static void prv_unpair_work(struct k_work *work)
{
    bt_addr_le_t     addr;
    char             str[BT_ADDR_LE_STR_LEN];
    k_spinlock_key_t key;
    bool             due;
    bool             save;
    int              rc;

    (void)work;
    key  = k_spin_lock(&s_lock);
    due  = s_unpair_due;
    bt_addr_le_copy(&addr, &s_unpair_addr);
    s_unpair_due = false;
    save = due && pp_seen_forget(&s_seen, addr.a.val,
                                 (addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U);
    k_spin_unlock(&s_lock, key);
    if (!due)
    {
        return;
    }
    bt_addr_le_to_str(&addr, str, sizeof(str));
    rc = bt_unpair(BT_ID_DEFAULT, &addr);
    if (rc != 0)
    {
        LOG_ERR("bond with %s not deleted (%d)", str, rc);
    }
    if (save)
    {
        prv_seen_work(&s_seen_work);
    }
}

BT_CONN_CB_DEFINE(s_conn_cb) = {
    .connected           = prv_connected,
    .disconnected        = prv_disconnected,
    .recycled            = prv_recycled,
    .security_changed    = prv_security,
    .le_param_req        = prv_param_req,
    .le_param_updated    = prv_param_updated,
    .le_phy_updated      = prv_phy_updated,
    .le_data_len_updated = prv_data_len_updated,
};

/* ---- Public API -------------------------------------------------------- */

int32_t central_init(const central_cb_t *cb)
{
    uint32_t i;
    int      rc;

    s_cb = cb;
    for (i = 0U; i < NT_SLOTS; i++)
    {
        s_links[i].slot = (uint8_t)i;
        k_work_init_delayable(&s_links[i].own_work, prv_own_work);
        k_work_init_delayable(&s_links[i].beacon_work, prv_beacon_work);
        s_links[i].sync_state = NT_SYNC_UNKNOWN;
    }
    nt_dups_init(&s_dups);
    nt_rec_init(&s_rec);
    nt_seen_reset(&s_rscan_seen);
    nt_seen_reset(&s_warned);
    pp_backoff_init(&s_backoff);
    pp_seen_init(&s_seen);
    k_work_init_delayable(&s_scan_work, prv_scan_work);
    k_work_init(&s_dl_work, prv_dl_work);
    k_work_init(&s_unpair_work, prv_unpair_work);
    k_work_init(&s_seen_work, prv_seen_work);

    rc = settings_subsys_init();
    if (rc == 0)
    {
        rc = settings_load_subtree(CENTRAL_SETTINGS_ROOT);
    }
    if (rc != 0)
    {
        LOG_ERR("settings load failed (%d): node list empty", rc);
    }
    prv_log_list("node list");

    rc = bt_conn_auth_info_cb_register(&s_auth_info_cb);
    if (rc != 0)
    {
        LOG_ERR("pairing callbacks not registered (%d)", rc);
    }
    rc = bt_enable(NULL);
    if (rc != 0)
    {
        LOG_ERR("Bluetooth enable failed (%d)", rc);
        return (int32_t)rc;
    }
    /* The bonds and the identity (step R8, CONFIG_BT_SETTINGS): loaded
     * after bt_enable(), before scanning. */
    rc = settings_load_subtree("bt");
    if (rc != 0)
    {
        LOG_ERR("Bluetooth settings load failed (%d): no bonds", rc);
    }
    LOG_INF("%u bond(s)", (unsigned int)prv_bond_count());
    /* Sync method D (R6): the links' anchor points. Without them the
     * links still work; only the beacons would miss their reference. */
    (void)anchor_init();
    if (bt_rand(&s_boot_id, sizeof(s_boot_id)) != 0)
    {
        s_boot_id = (uint32_t)k_cycle_get_32();
        LOG_WRN("no random boot_id: cycle counter used");
    }
    LOG_INF("SYNC_BEACON boot_id 0x%08x", (unsigned int)s_boot_id);
    prv_scan_kick();
    return 0;
}

int32_t central_send(uint8_t node_id, const uint8_t *frame, uint16_t len)
{
    struct bt_conn  *conn = NULL;
    central_link_t  *l;
    k_spinlock_key_t key;
    bool             clash;
    int              rc;

    if ((frame == NULL) || (len < PROTO_REQ_OVERHEAD) ||
        (len > CENTRAL_SEND_MAX))
    {
        return -EINVAL;
    }
    l = prv_ready_link(node_id, &conn);
    if (l == NULL)
    {
        return -ENOENT;
    }
    /* One ATT write: a link whose MTU exchange gave less than 498 takes
     * less (step 10b-3: DFU_SMP up to 495). */
    if ((uint32_t)len + 3U > (uint32_t)bt_gatt_get_mtu(conn))
    {
        bt_conn_unref(conn);
        return -EMSGSIZE;
    }
    key   = k_spin_lock(&s_lock);
    clash = l->own_pending && (l->own_step < CENTRAL_OWN_COUNT) &&
            (frame[2] == s_own_ids[l->own_step]) &&
            (frame[3] == l->own_seq);
    k_spin_unlock(&s_lock, key);
    if (clash)
    {
        bt_conn_unref(conn);
        return -EBUSY;
    }
    rc = bt_gatt_write_without_response(conn, l->cmd_handle, frame, len,
                                        false);
    bt_conn_unref(conn);
    return (int32_t)rc;
}

bool central_is_ready(uint8_t node_id)
{
    return (prv_ready_link(node_id, NULL) != NULL);
}

size_t central_ready_nodes(uint8_t *ids, size_t cap)
{
    k_spinlock_key_t key;
    size_t           n = 0U;
    uint32_t         i;

    if (ids == NULL)
    {
        return 0U;
    }
    key = k_spin_lock(&s_lock);
    for (i = 0U; (i < NT_SLOTS) && (n < cap); i++)
    {
        if (s_links[i].state == LINK_READY)
        {
            ids[n] = s_links[i].node_id;
            n++;
        }
    }
    k_spin_unlock(&s_lock, key);
    return n;
}

void central_time_refresh(void)
{
    k_spinlock_key_t key;
    uint32_t         i;
    bool             now;

    for (i = 0U; i < NT_SLOTS; i++)
    {
        key = k_spin_lock(&s_lock);
        now = false;
        if (s_links[i].state == LINK_READY)
        {
            /* Before the polls start, GET_TIME is the last setup request
             * and comes anyway. */
            s_links[i].time_asap = s_links[i].polling;
            now = s_links[i].polling && !s_links[i].own_pending;
        }
        k_spin_unlock(&s_lock, key);
        if (now)
        {
            (void)k_work_reschedule(&s_links[i].own_work, K_NO_WAIT);
        }
    }
}

size_t central_time_view(central_time_t *out, size_t cap)
{
    k_spinlock_key_t key;
    size_t           n = 0U;
    uint32_t         i;

    if (out == NULL)
    {
        return 0U;
    }
    key = k_spin_lock(&s_lock);
    for (i = 0U; (i < NT_SLOTS) && (n < cap); i++)
    {
        if (s_links[i].state == LINK_READY)
        {
            out[n].node_id      = s_links[i].node_id;
            out[n].sync_state   = s_links[i].sync_state;
            out[n].proto_ver    = s_links[i].proto_ver;
            out[n].time_answers = s_links[i].time_answers;
            n++;
        }
    }
    k_spin_unlock(&s_lock, key);
    return n;
}

size_t central_links(central_link_info_t *out, size_t cap)
{
    struct bt_conn_info  info;
    central_link_info_t *o;
    central_link_t      *l;
    struct bt_conn      *conn;
    k_spinlock_key_t     key;
    link_state_t         st;
    size_t               n = 0U;
    uint32_t             i;

    if (out == NULL)
    {
        return 0U;
    }
    for (i = 0U; (i < NT_SLOTS) && (n < cap); i++)
    {
        l    = &s_links[i];
        conn = prv_link_conn(l);
        if (conn == NULL)
        {
            continue;
        }
        o = &out[n];
        (void)memset(o, 0, sizeof(*o));
        key = k_spin_lock(&s_lock);
        st              = l->state;
        o->slot         = l->slot;
        o->node_id      = l->node_id;
        o->wheel        = l->wheel;
        o->sync_state   = l->sync_state;
        o->security     = l->security;
        o->rssi_dbm     = l->rssi;
        (void)memcpy(o->bt_addr, l->addr.a.val, sizeof(o->bt_addr));
        o->bt_addr_type = (l->addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U;
        k_spin_unlock(&s_lock, key);
        if (st == LINK_READY)
        {
            o->link_state = CENTRAL_LS_READY;
            o->rssi_dbm   = prv_read_rssi(conn, o->rssi_dbm);
        }
        else if (st == LINK_SETUP)
        {
            o->link_state = CENTRAL_LS_SETUP;
        }
        else
        {
            o->link_state = CENTRAL_LS_CONNECTING;
        }
        if ((st != LINK_CONNECTING) && (bt_conn_get_info(conn, &info) == 0))
        {
            o->interval_1250us = (uint16_t)(info.le.interval_us / 1250U);
            o->phy = (uint8_t)((info.le.phy->tx_phy & 0x0FU) |
                               ((info.le.phy->rx_phy & 0x0FU) << 4));
            o->att_mtu = bt_gatt_get_mtu(conn);
        }
        bt_conn_unref(conn);
        n++;
    }
    return n;
}

bool central_get_stats(uint8_t slot, central_stats_t *stats)
{
    k_spinlock_key_t key;
    bool             used;

    if ((stats == NULL) || (slot >= NT_SLOTS))
    {
        return false;
    }
    key  = k_spin_lock(&s_lock);
    used = (s_links[slot].state != LINK_IDLE);
    if (used)
    {
        *stats = s_links[slot].stats;
    }
    k_spin_unlock(&s_lock, key);
    return used;
}

uint32_t central_connect_count(void)
{
    k_spinlock_key_t key = k_spin_lock(&s_lock);
    uint32_t         n   = s_connects;

    k_spin_unlock(&s_lock, key);
    return n;
}

void central_get_nodes(nt_list_t *list)
{
    k_spinlock_key_t key;

    if (list == NULL)
    {
        return;
    }
    key   = k_spin_lock(&s_lock);
    *list = s_list;
    k_spin_unlock(&s_lock, key);
}

int32_t central_set_nodes(const uint8_t *ids, size_t count)
{
    struct bt_conn  *drop[NT_SLOTS];
    uint8_t          buf[1U + NT_LIST_MAX];
    nt_list_t        l;
    k_spinlock_key_t key;
    size_t           n;
    size_t           ndrop = 0U;
    uint32_t         i;
    int              rc;

    if (nt_list_set(&l, ids, count) != 0)
    {
        return -EINVAL;
    }
    n  = nt_list_store(&l, buf, sizeof(buf));
    rc = settings_save_one(CENTRAL_SETTINGS_NODES, buf, n);
    if (rc != 0)
    {
        LOG_ERR("node list save failed (%d)", rc);
        return (int32_t)rc;
    }
    key    = k_spin_lock(&s_lock);
    s_list = l;
    for (i = 0U; i < NT_SLOTS; i++)
    {
        if ((s_links[i].conn != NULL) &&
            !nt_list_allows(&l, s_links[i].node_id))
        {
            drop[ndrop] = bt_conn_ref(s_links[i].conn);
            ndrop++;
        }
    }
    k_spin_unlock(&s_lock, key);
    prv_log_list("node list set");
    for (i = 0U; i < ndrop; i++)
    {
        rc = bt_conn_disconnect(drop[i], BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        if ((rc != 0) && (rc != -ENOTCONN))
        {
            LOG_WRN("disconnect failed (%d)", rc);
        }
        bt_conn_unref(drop[i]);
    }
    if (ndrop > 0U)
    {
        LOG_INF("%u node(s) not in the list: disconnected",
                (unsigned int)ndrop);
    }
    prv_scan_kick();
    return 0;
}

void central_scan(uint16_t duration_s)
{
    if (duration_s == 0U)
    {
        s_rscan_until_ms = (s_rscan_until_ms != 0) ? 1 : 0;
        LOG_INF("R_SCAN stop");
    }
    else
    {
        nt_seen_reset(&s_rscan_seen);
        s_rscan_until_ms = k_uptime_get() + ((int64_t)duration_s * 1000);
        LOG_INF("R_SCAN for %u s", (unsigned int)duration_s);
    }
    prv_scan_kick();
}

bool central_scanning(void)
{
    return s_scan_on;
}

size_t central_dups(nt_dup_t *out, size_t cap)
{
    k_spinlock_key_t key = k_spin_lock(&s_lock);
    size_t           n;

    nt_dup_expire(&s_dups, k_uptime_get_32());
    n = nt_dup_list(&s_dups, out, cap);
    k_spin_unlock(&s_lock, key);
    return n;
}

size_t central_refused(pp_refused_t *out, size_t cap)
{
    k_spinlock_key_t key = k_spin_lock(&s_lock);
    size_t           n   = pp_refused_list(&s_backoff, k_uptime_get_32(),
                                           out, cap);

    k_spin_unlock(&s_lock, key);
    return n;
}

typedef struct
{
    central_bond_t *out;
    size_t          cap;
    size_t          n;
} central_bond_ctx_t;

static void prv_bond_entry(const struct bt_bond_info *info, void *user_data)
{
    central_bond_ctx_t *c = (central_bond_ctx_t *)user_data;
    central_bond_t     *b;

    if (c->n >= c->cap)
    {
        return;
    }
    b = &c->out[c->n];
    (void)memcpy(b->bt_addr, info->addr.a.val, sizeof(b->bt_addr));
    b->bt_addr_type = (info->addr.type == BT_ADDR_LE_PUBLIC) ? 0U : 1U;
    b->node_id      = 0U;
    c->n++;
}

size_t central_bonds(central_bond_t *out, size_t cap)
{
    central_bond_ctx_t c = { out, cap, 0U };
    k_spinlock_key_t   key;
    size_t             i;

    if (out == NULL)
    {
        return 0U;
    }
    bt_foreach_bond(BT_ID_DEFAULT, prv_bond_entry, &c);
    key = k_spin_lock(&s_lock);
    for (i = 0U; i < c.n; i++)
    {
        out[i].node_id = pp_seen_id(&s_seen, out[i].bt_addr,
                                    out[i].bt_addr_type);
    }
    k_spin_unlock(&s_lock, key);
    return c.n;
}

int32_t central_unpair(const uint8_t *addr, uint8_t type, uint8_t *left)
{
    bt_addr_le_t     a;
    k_spinlock_key_t key;
    bool             all = (type == PP_UNPAIR_ALL);
    bool             save;
    int              rc;

    if ((left == NULL) || (!all && ((addr == NULL) || (type > 1U))))
    {
        return -EINVAL;
    }
    if (!all)
    {
        a.type = (type == 0U) ? BT_ADDR_LE_PUBLIC : BT_ADDR_LE_RANDOM;
        (void)memcpy(a.a.val, addr, sizeof(a.a.val));
        if (!bt_le_bond_exists(BT_ID_DEFAULT, &a))
        {
            *left = (uint8_t)prv_bond_count();
            return -ENOENT;
        }
    }
    /* Also closes the node's link: it pairs again at its next connection
     * if its window is open, else it is refused and backs off. */
    rc = bt_unpair(BT_ID_DEFAULT, all ? NULL : &a);
    key = k_spin_lock(&s_lock);
    pp_clear(&s_backoff, all ? NULL : addr, type);
    save = pp_seen_forget(&s_seen, all ? NULL : addr, type);
    k_spin_unlock(&s_lock, key);
    if (save)
    {
        prv_seen_work(&s_seen_work);
    }
    *left = (uint8_t)prv_bond_count();
    LOG_INF("R_UNPAIR %s: %d, %u bond(s) left", all ? "all" : "one", rc,
            (unsigned int)*left);
    prv_scan_kick();
    return (int32_t)rc;
}

/* Download start or end: ask the other links for their interval
 * (system workqueue: HCI commands, not from a Bluetooth callback). */
static void prv_dl_work(struct k_work *work)
{
    struct bt_conn *conn;
    central_link_t *l;
    uint8_t         node_id = s_dl_node;
    uint16_t        lo      = 0U;
    uint16_t        hi      = 0U;
    uint32_t        i;

    (void)work;
    if (node_id != 0U)
    {
        LOG_INF("download from node %u: other nodes to %u ms, scan paused",
                (unsigned int)node_id,
                (unsigned int)((NT_ITV_OTHER * 125U) / 100U));
    }
    else
    {
        LOG_INF("download over: nodes back to 15-30 ms");
    }
    nt_interval_for(node_id, &lo, &hi);
    for (i = 0U; i < NT_SLOTS; i++)
    {
        l = &s_links[i];
        /* Slow down every other ready link; afterwards, restore only the
         * links slowed here. The download node asks for its own interval
         * when it ends, and asking it too collides (HCI 0x3A, seen in R5). */
        if ((l->state != LINK_READY) || (l->node_id == node_id) ||
            ((node_id == 0U) && !l->slowed))
        {
            continue;
        }
        conn = prv_link_conn(l);
        if (conn != NULL)
        {
            prv_param_update(l, conn, lo, hi);
            l->slowed = (node_id != 0U);
            bt_conn_unref(conn);
        }
    }
    prv_scan_kick();
}

void central_stop(void)
{
    k_spinlock_key_t key;
    struct bt_conn *conn;
    uint32_t        i;
    uint32_t        waited = 0U;
    bool            open   = true;
    int             rc;

    s_stopped = true;   /* prv_scan_work no longer scans or connects */
    (void)k_work_cancel_delayable(&s_scan_work);
    rc = bt_le_scan_stop();
    if ((rc != 0) && (rc != -EALREADY))
    {
        LOG_WRN("scan stop failed (%d)", rc);
    }
    for (i = 0U; i < NT_SLOTS; i++)
    {
        conn = prv_link_conn(&s_links[i]);
        if (conn != NULL)
        {
            /* 0x15: the node knows at once, instead of at its supervision
             * timeout (4 s), and advertises again. */
            rc = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_POWER_OFF);
            if ((rc != 0) && (rc != -ENOTCONN))
            {
                LOG_WRN("slot %u: disconnect failed (%d)", (unsigned int)i,
                        rc);
            }
            bt_conn_unref(conn);
        }
    }
    while (open && (waited < CENTRAL_STOP_WAIT_MS))
    {
        k_msleep(10);
        waited += 10U;
        key  = k_spin_lock(&s_lock);
        open = false;
        for (i = 0U; i < NT_SLOTS; i++)
        {
            open = open || (s_links[i].state != LINK_IDLE);
        }
        k_spin_unlock(&s_lock, key);
    }
    LOG_INF("links closed%s after %u ms", open ? " (not all)" : "",
            (unsigned int)waited);
}

void central_set_download(uint8_t node_id)
{
    if (node_id == s_dl_node)
    {
        return;
    }
    s_dl_node = node_id;
    (void)k_work_submit(&s_dl_work);
}
