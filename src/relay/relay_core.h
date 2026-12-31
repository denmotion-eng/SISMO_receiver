/**
 * @file    relay_core.h
 * @brief   Relay protocol logic with no Zephyr dependency (step R4):
 *          envelope parse and encode, routing rules, the table of requests
 *          in flight, the download tracker, and the receiver's response
 *          payloads (docs/relay_protocol.md). Host-tested on native_sim.
 *
 * Envelope on the USB line: 00 | COBS( addr u8 | node frame ) | 00.
 */

#ifndef RELAY_CORE_H
#define RELAY_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rclock.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Addresses (section 2.1) ------------------------------------------- */

#define RELAY_ADDR_RECEIVER     (0x00U)
#define RELAY_ADDR_ALL          (0xFFU)

/* ---- Relay status codes (section 3) ------------------------------------ */

#define RELAY_ST_NO_NODE        (0x20U)
#define RELAY_ST_NODE_LOST      (0x21U)
#define RELAY_ST_RELAY_FULL     (0x22U)
#define RELAY_ST_REFUSED        (0x23U)
#define RELAY_ST_DL_ACTIVE      (0x24U)
#define RELAY_ST_GPS_NOT_READY  (0x25U)
#define RELAY_ST_NOT_ALL_SYNCED (0x26U)
#define RELAY_ST_NO_CLOCK       (0x27U)

/* ---- Receiver commands and events (section 5) -------------------------- */

#define RELAY_CMD_R_GET_VERSION (0x80U)
#define RELAY_CMD_R_GET_STATUS  (0x81U)
#define RELAY_CMD_R_SCAN        (0x82U)
#define RELAY_CMD_R_GET_NODES   (0x83U)
#define RELAY_CMD_R_SET_NODES   (0x84U)
#define RELAY_CMD_R_SET_TIME    (0x85U)
#define RELAY_CMD_R_GET_TIME    (0x86U)
#define RELAY_CMD_R_GET_BONDS   (0x87U)
#define RELAY_CMD_R_UNPAIR      (0x88U)
#define RELAY_CMD_R_REBOOT      (0x8EU)
#define RELAY_CMD_R_ENTER_UF2   (0x8FU)

#define RELAY_EVT_R_NODE_STATE  (0xF0U)
#define RELAY_EVT_R_SCAN_RESULT (0xF1U)
#define RELAY_EVT_R_START_RESULT (0xF2U)

/* 2 from R6: R_SET_TIME with GPS quality, R_GET_TIME, sync_state in
 * R_GET_STATUS and R_NODE_STATE (6 bytes). */
/* 3 from R7: R_START_RESULT, the last start-all in R_GET_STATUS,
 * NO_CLOCK. */
/* 4 from R8: security and pair_error in R_NODE_STATE (8 bytes), security in
 * the R_GET_STATUS node entries (27 bytes) and its refused list,
 * R_GET_BONDS, R_UNPAIR (SISMO_node docs/security.md 5). */
#define RELAY_PROTOCOL_VERSION  (4U)

/* ---- Sizes (section 2.2) ----------------------------------------------- */

/** Largest request frame to a node: its Command characteristic, ATT MTU
 *  498 - 3 (SISMO_node step 10b-3, for DFU_SMP; 64 before). */
#define RELAY_REQ_MAX           (495U)
/** Largest host -> receiver envelope. */
#define RELAY_ENV_IN_MAX        (RELAY_REQ_MAX + 1U)
/** Receiver input buffer: a longer envelope is dropped. */
#define RELAY_RX_BUF            (520U)
/** Largest receiver -> host frame and envelope. */
#define RELAY_FRAME_OUT_MAX     (512U)
#define RELAY_ENV_OUT_MAX       (RELAY_FRAME_OUT_MAX + 1U)
/** Wire bytes for an envelope of n bytes: COBS plus two delimiters. */
#define RELAY_WIRE_LEN(n)       ((n) + ((n) / 254U) + 1U + 2U)

/** A request in flight, or a download, is forgotten after this long. */
#define RELAY_INFLIGHT_MS       (5000U)
/** Requests in flight, all nodes together. */
#define RELAY_TRACK_MAX         (16U)

/** R_GET_STATUS: node entry and duplicate entry sizes. */
#define RELAY_NODE_ENTRY_LEN    (27U)
#define RELAY_DUP_ENTRY_LEN     (8U)
#define RELAY_MAX_NODES         (4U)
#define RELAY_MAX_DUPS          (4U)
/** R_GET_STATUS: refused entry size, and how many (R8). */
#define RELAY_REFUSED_ENTRY_LEN (9U)
#define RELAY_MAX_REFUSED       (4U)

/* ---- Envelope ---------------------------------------------------------- */

/** A parsed host -> receiver envelope. frame points into the input. */
typedef struct
{
    uint8_t        addr;
    const uint8_t *frame;
    uint16_t       frame_len;
    uint8_t        id;
    uint8_t        seq;
    const uint8_t *payload;
    uint16_t       payload_len;
} relay_env_t;

/**
 * Parse a decoded host -> receiver envelope: addr, then one request frame
 * whose len field is the rest of the envelope and whose CRC is good.
 * @return 0, or -EINVAL (dropped without a reply).
 */
int32_t relay_env_parse(const uint8_t *env, size_t len, relay_env_t *out);

/**
 * Write 00 | COBS(env) | 00 into out.
 * @return 0, or -EINVAL if out is too small.
 */
int32_t relay_env_encode(const uint8_t *env, size_t env_len, uint8_t *out,
                         size_t cap, size_t *out_len);

/**
 * Build an envelope holding a response frame from the receiver: addr, then
 * | len | id | seq | status | payload | crc |. The payload is copied.
 * @return 0, or -EINVAL if it does not fit.
 */
int32_t relay_env_response(uint8_t addr, uint8_t id, uint8_t seq,
                           uint8_t status, const uint8_t *payload,
                           uint16_t payload_len, uint8_t *env, size_t cap,
                           size_t *env_len);

/* ---- Routing rules (sections 3 and 4.3) -------------------------------- */

/** True if a command to every node (addr 0xFF) is allowed (closed list). */
bool relay_all_allowed(uint8_t id);

/**
 * Check a host request to a node or to every node.
 * @return 0 to forward, or RELAY_ST_REFUSED (SYNC_BEACON, longer than 64
 *         bytes, or not allowed to 0xFF).
 */
uint8_t relay_check_node_request(const relay_env_t *env);

/* ---- Requests in flight (section 4.1) ---------------------------------- */

typedef struct
{
    bool     used;
    uint8_t  node_id;
    uint8_t  id;
    uint8_t  seq;
    uint32_t t_ms;
} relay_track_entry_t;

typedef struct
{
    relay_track_entry_t e[RELAY_TRACK_MAX];
} relay_track_t;

void relay_track_init(relay_track_t *t);

/**
 * Add a host request sent to a node. A retry of the same (node, id, seq)
 * refreshes its time instead of taking a second entry.
 * @return 0, or -ENOMEM if the table is full.
 */
int32_t relay_track_add(relay_track_t *t, uint8_t node_id, uint8_t id,
                        uint8_t seq, uint32_t now_ms);

/** True if (node, id, seq) is in flight. */
bool relay_track_has(const relay_track_t *t, uint8_t node_id, uint8_t id,
                     uint8_t seq);

/** A response arrived: remove its entry. @return true if it was there. */
bool relay_track_take(relay_track_t *t, uint8_t node_id, uint8_t id,
                      uint8_t seq);

/** Forget entries older than RELAY_INFLIGHT_MS. @return how many. */
uint32_t relay_track_expire(relay_track_t *t, uint32_t now_ms);

/**
 * The node's link dropped: remove one of its entries into *out.
 * Call until it returns false; each entry gets a NODE_LOST response.
 */
bool relay_track_pop_node(relay_track_t *t, uint8_t node_id,
                          relay_track_entry_t *out);

/* ---- Download (section 4.4) -------------------------------------------- */

typedef struct
{
    uint8_t  node_id;      /**< 0: no download */
    uint32_t last_ms;      /**< Request, response or last chunk */
} relay_dl_t;

void relay_dl_init(relay_dl_t *dl);

/** SESS_READ to node_id: 0 to forward, or RELAY_ST_DL_ACTIVE. */
uint8_t relay_dl_check(const relay_dl_t *dl, uint8_t node_id);

/** SESS_READ forwarded to node_id: the download is taken by that node. */
void relay_dl_begin(relay_dl_t *dl, uint8_t node_id, uint32_t now_ms);

/** A SESS_READ response from node_id; not OK ends the download. */
void relay_dl_response(relay_dl_t *dl, uint8_t node_id, uint8_t status,
                       uint32_t now_ms);

/** A BULK_DATA chunk from node_id. */
void relay_dl_chunk(relay_dl_t *dl, uint8_t node_id, uint32_t now_ms);

/** BULK_END, or the node's link dropped. */
void relay_dl_end(relay_dl_t *dl, uint8_t node_id);

/** End a download quiet for RELAY_INFLIGHT_MS. @return true if ended. */
bool relay_dl_expire(relay_dl_t *dl, uint32_t now_ms);

/* ---- Receiver payloads (section 5) ------------------------------------- */

/** R_GET_VERSION response fields. Strings are copied, cut to 8 bytes. */
typedef struct
{
    uint8_t     major;
    uint8_t     minor;
    uint8_t     patch;
    const char *extra;
    const char *git_hash;
} relay_version_t;

#define RELAY_VERSION_PAYLOAD_LEN (23U)

/** @return payload length (23). out holds at least 23 bytes. */
uint16_t relay_pack_version(const relay_version_t *v, uint8_t *out);

/** One R_GET_STATUS node entry (26 bytes on the wire). */
typedef struct
{
    uint8_t  slot;
    uint8_t  node_id;
    uint8_t  wheel;
    uint8_t  link_state;      /**< 0 connecting, 1 setting up, 2 ready */
    uint8_t  bt_addr[6];      /**< Little-endian, as Zephyr gives it */
    uint8_t  bt_addr_type;    /**< 0 public, 1 random */
    int8_t   rssi_dbm;
    uint16_t interval_1250us;
    uint8_t  phy;             /**< TX low nibble, RX high nibble */
    uint16_t att_mtu;
    uint32_t events_forwarded;
    uint32_t events_dropped;
    uint8_t  sync_state;      /**< Node GET_TIME; 0xFF not known (R6) */
    uint8_t  security;        /**< RELAY_SEC_* (R8)                  */
} relay_node_entry_t;

typedef struct
{
    uint8_t node_id;
    uint8_t bt_addr[6];
    uint8_t bt_addr_type;
} relay_dup_entry_t;

/** A node in its 60 s back-off after a refusal (R8). */
typedef struct
{
    uint8_t node_id;
    uint8_t bt_addr[6];
    uint8_t bt_addr_type;
    uint8_t pair_error;      /**< As in R_NODE_STATE */
} relay_refused_entry_t;

typedef struct
{
    uint8_t                   clock_state;
    uint8_t                   scanning;
    uint8_t                   count;
    relay_node_entry_t        node[RELAY_MAX_NODES];
    uint8_t                   dup_count;
    relay_dup_entry_t         dup[RELAY_MAX_DUPS];
    /** Last start-all (R7): u32 age_ms then the R_START_RESULT payload;
     *  last_len 0 if none since boot. */
    uint8_t                   last_len;
    uint8_t                   last[4U + 15U + (2U * RELAY_MAX_NODES)];
    uint8_t                   refused_count;
    relay_refused_entry_t     refused[RELAY_MAX_REFUSED];
} relay_status_t;

/**
 * Pack the R_GET_STATUS response.
 * @return payload length, or 0 if count, dup_count or refused_count is too
 *         large or cap is too small.
 */
uint16_t relay_pack_status(const relay_status_t *st, uint8_t *out,
                           size_t cap);

/** Link security (R8), as the node's BOND_LIST link_security. */
#define RELAY_SEC_NONE          (0U)
#define RELAY_SEC_ENCRYPTED     (1U)
#define RELAY_SEC_BONDED        (2U)

/** Largest R_GET_STATUS payload: 5 + 4 x 27 + 4 x 8 + 27 + 1 + 4 x 9. */
#define RELAY_STATUS_MAX        (5U + (RELAY_MAX_NODES * RELAY_NODE_ENTRY_LEN) + \
                                 (RELAY_MAX_DUPS * RELAY_DUP_ENTRY_LEN) + \
                                 (4U + RELAY_START_RESULT_MAX) + 1U + \
                                 (RELAY_MAX_REFUSED * RELAY_REFUSED_ENTRY_LEN))

#define RELAY_NODE_STATE_LEN    (8U)

/** R_NODE_STATE payload (8 bytes; sync_state from R6, security and
 *  pair_error from R8). */
uint16_t relay_pack_node_state(uint8_t node_id, uint8_t slot,
                               uint8_t link_state, uint8_t reason,
                               uint8_t wheel, uint8_t sync_state,
                               uint8_t security, uint8_t pair_error,
                               uint8_t *out);

/* ---- Bonds (section 5, step R8) ---------------------------------------- */

/** The receiver's bonds (CONFIG_BT_MAX_PAIRED). */
#define RELAY_BONDS_MAX         (8U)
#define RELAY_BOND_ENTRY_LEN    (8U)
#define RELAY_BONDS_PAYLOAD_MAX (2U + (RELAY_BONDS_MAX * RELAY_BOND_ENTRY_LEN))
/** R_UNPAIR bt_addr_type: every bond. */
#define RELAY_UNPAIR_ALL        (0xFFU)

typedef struct
{
    uint8_t bt_addr[6];
    uint8_t bt_addr_type;   /**< 0 public, 1 random */
    uint8_t node_id;        /**< Last seen at that address, 0 unknown */
} relay_bond_t;

/** R_GET_BONDS payload: u8 count, u8 max, count x (addr, type, node_id).
 *  @return length, or 0 if count is over RELAY_BONDS_MAX. */
uint16_t relay_pack_bonds(const relay_bond_t *b, size_t count, uint8_t *out);

/**
 * Check an R_UNPAIR payload: u8[6] bt_addr, u8 bt_addr_type (0, 1, or 0xFF
 * every bond).
 * @return 0 (addr and *type set), PROTO_ST_BAD_LENGTH or PROTO_ST_BAD_PARAM.
 */
uint8_t relay_parse_unpair(const uint8_t *payload, uint16_t len,
                           uint8_t *addr, uint8_t *type);

/** R_SCAN_RESULT payload: addr 6, type, rssi, node_id, flags, name 16. */
#define RELAY_SCAN_RESULT_LEN   (26U)
#define RELAY_SCAN_NAME_LEN     (16U)
#define RELAY_SCAN_F_CONNECTED  (0x01U)
#define RELAY_SCAN_F_LISTED     (0x02U)
#define RELAY_SCAN_F_DUPLICATE  (0x04U)

/** R_SCAN_RESULT payload; the name is cut to 16 bytes, zero-padded. */
uint16_t relay_pack_scan_result(const uint8_t *bt_addr, uint8_t addr_type,
                                int8_t rssi_dbm, uint8_t node_id,
                                uint8_t flags, const uint8_t *name,
                                size_t name_len, uint8_t *out);

/** Largest node list (R_SET_NODES, section 5). */
#define RELAY_NODES_MAX         (8U)

/**
 * Check an R_SET_NODES payload: u8 count (0-8), then count IDs.
 * @return 0 (ids and *count set), or PROTO_ST_BAD_LENGTH.
 */
uint8_t relay_parse_set_nodes(const uint8_t *payload, uint16_t len,
                              const uint8_t **ids, uint8_t *count);

/**
 * Check an R_SCAN payload: u16 duration_s.
 * @return 0 (*duration_s set), or PROTO_ST_BAD_LENGTH.
 */
uint8_t relay_parse_scan(const uint8_t *payload, uint16_t len,
                         uint16_t *duration_s);

/* ---- Clock commands (sections 5 and 7, step R6) ------------------------ */

#define RELAY_SET_TIME_REQ_LEN  (16U)
#define RELAY_SET_TIME_RSP_LEN  (6U)
#define RELAY_GET_TIME_LEN      (29U)

/** An R_SET_TIME request. */
typedef struct
{
    int64_t    utc_us;
    uint8_t    mode;     /**< 0 step to GPS, 1 GPS sample, 2 host clock */
    rc_gps_q_t q;        /**< GPS quality fields (sent as 0 in mode 2)  */
} relay_set_time_t;

/**
 * Check an R_SET_TIME payload: i64 utc_us, u8 mode, u8 fix_type,
 * u8 num_sv, u8 gps_flags, u32 t_acc_ns. The mode is checked by the clock.
 * @return 0 (*out set), or PROTO_ST_BAD_LENGTH.
 */
uint8_t relay_parse_set_time(const uint8_t *payload, uint16_t len,
                             relay_set_time_t *out);

/** R_SET_TIME response: i32 offset_us, u8 applied, u8 gps_quality.
 *  @return 6. out holds at least 6 bytes. */
uint16_t relay_pack_set_time(const rc_set_rsp_t *r, uint8_t *out);

/** R_GET_TIME response (29 bytes). @return 29. */
uint16_t relay_pack_get_time(const rc_info_t *i, uint8_t *out);

/* ---- Arrival stamps of host frames (R_SET_TIME, step R6) --------------- */

/*
 * The USB ISR stamps each 0x00 byte it puts into the receive ring; the
 * relay thread takes the stamps in the same order as it reads the 0x00
 * bytes. A frame's arrival is the stamp of the 0x00 that ends it, so the
 * relay thread's own delays do not count. More than RELAY_STAMP_N
 * delimiters ahead of the thread: the oldest stamps are lost (reported).
 */
#define RELAY_STAMP_N           (16U)

typedef struct
{
    uint32_t put;                 /**< 0x00 bytes stamped (ISR)       */
    uint32_t taken;               /**< 0x00 bytes taken (thread)      */
    int64_t  t_us[RELAY_STAMP_N];
} relay_stamp_t;

void relay_stamp_init(relay_stamp_t *s);

/** ISR: n bytes just put into the ring, received at t_us. */
void relay_stamp_put(relay_stamp_t *s, const uint8_t *b, size_t n,
                     int64_t t_us);

/**
 * Thread: the byte just read from the ring is 0x00.
 * @return true and *t_us its stamp, or false if the stamp was lost.
 */
bool relay_stamp_take(relay_stamp_t *s, int64_t *t_us);

/* ---- Retry rule for state-changing receiver commands (section 5) ------- */

/** Largest response payload kept for a retry (R_SET_TIME). */
#define RELAY_DEDUP_PL_MAX      (8U)

/** The last state-changing receiver command, its status and payload. */
typedef struct
{
    bool     used;
    uint8_t  id;
    uint8_t  seq;
    uint8_t  status;
    uint32_t t_ms;
    uint8_t  pl[RELAY_DEDUP_PL_MAX];
    uint16_t pl_len;
} relay_dedup_t;

/**
 * True if (id, seq) repeats the last command within RELAY_INFLIGHT_MS:
 * answer *status again and do not run it.
 */
bool relay_dedup_check(const relay_dedup_t *d, uint8_t id, uint8_t seq,
                       uint32_t now_ms, uint8_t *status);

/** Remember a command that was run, with the status it was answered
 *  (no payload). */
void relay_dedup_store(relay_dedup_t *d, uint8_t id, uint8_t seq,
                       uint8_t status, uint32_t now_ms);

/** After relay_dedup_store(): keep the response payload too (cut to
 *  RELAY_DEDUP_PL_MAX). */
void relay_dedup_store_payload(relay_dedup_t *d, const uint8_t *pl,
                               uint16_t len);

/** The stored payload of the last command; *len 0 if none. */
const uint8_t *relay_dedup_payload(const relay_dedup_t *d, uint16_t *len);

/* ---- REC_START_ALL to every node (section 4.3, RP-14, step R7) --------- */

/** A future start_at_us must be at least this far ahead of the receiver
 *  clock (the check below and the fan-out take 30-120 ms; the node itself
 *  wants 10 ms). */
#define RELAY_START_MARGIN_US   (200000LL)
/** After the check: at least this lead left when the start goes out, else
 *  refused for every node, so no node is left near its 10 ms minimum and
 *  some start while others refuse. */
#define RELAY_START_LATE_US     (50000LL)
/** Longest wait for a fresh GET_TIME from every node. */
#define RELAY_SC_WAIT_MS        (500U)
/** First node protocol with time sync (node step 9). */
#define RELAY_SC_PROTO_SYNC     (2U)

/**
 * Read REC_START_ALL's start_flags and start_at_us (28 bytes: protocol 1
 * form, flags 0; 29 bytes: flags at 20).
 * @return false for another length.
 */
bool relay_start_all_parse(const uint8_t *payload, uint16_t len,
                           uint8_t *flags, int64_t *start_at_us);

/** True if a future start is less than RELAY_START_MARGIN_US ahead of
 *  utc_now_us (start_at_us 0, start now, never is). */
bool relay_start_too_soon(int64_t start_at_us, int64_t utc_now_us);

/** True if, after the check, a future start has less than
 *  RELAY_START_LATE_US left (start_at_us 0 never has). */
bool relay_start_too_late(int64_t start_at_us, int64_t utc_now_us);

/** A ready node's clock as the central last read it. */
typedef struct
{
    uint8_t  node_id;
    uint8_t  sync_state;
    uint8_t  proto_ver;     /**< 0 unknown: checked like a new node */
    uint32_t time_answers;  /**< GET_TIME answers read on the link  */
} relay_sc_node_t;

/** The check before a REC_START_ALL to 0xFF. */
typedef struct
{
    bool     active;
    uint8_t  n;
    uint8_t  node_id[RELAY_MAX_NODES];
    uint32_t answers[RELAY_MAX_NODES];
    uint32_t t0_ms;
} relay_sc_t;

typedef enum
{
    RELAY_SC_WAIT   = 0,   /* a fresh answer is still missing    */
    RELAY_SC_GO     = 1,   /* every checked node is locked       */
    RELAY_SC_REFUSE = 2    /* one is not, or no answer in time   */
} relay_sc_result_t;

/**
 * Start the check: remember the ready nodes with time sync (protocol 2 or
 * not known yet) and their answer counts, before asking each for GET_TIME.
 */
void relay_sc_begin(relay_sc_t *sc, const relay_sc_node_t *v, size_t n,
                    uint32_t now_ms);

/**
 * With the nodes ready now: a node is fresh once its answer count moved.
 * REFUSE as soon as a fresh node is not locked, or at RELAY_SC_WAIT_MS with
 * one not fresh; GO when every node still ready is fresh and locked. A node
 * that left meanwhile is not waited for (a missing node does not block the
 * start, RP-14). Clears active unless WAIT.
 */
relay_sc_result_t relay_sc_step(relay_sc_t *sc, const relay_sc_node_t *v,
                                size_t n, uint32_t now_ms);

/* ---- Start-all result (section 5.1, step R7) ------------------------- */

/** Longest wait for every node's answer to a REC_START_ALL to 0xFF. */
#define RELAY_SR_WAIT_MS        (2000U)
/** A node's status in R_START_RESULT when it never answered. */
#define RELAY_SR_NO_ANSWER      (0xFFU)
/** R_START_RESULT outcome. */
#define RELAY_SR_ALL            (0U)   /* every node started              */
#define RELAY_SR_NONE           (1U)   /* every node answered, none OK    */
#define RELAY_SR_SPLIT          (2U)   /* some started, some refused      */
#define RELAY_SR_INCOMPLETE     (3U)   /* a node never answered: unknown  */
/** R_START_RESULT payload: 15 bytes + 2 per node. */
#define RELAY_START_RESULT_MAX  (15U + (2U * RELAY_MAX_NODES))

typedef struct
{
    bool     active;      /**< Waiting for answers                    */
    uint8_t  seq;         /**< The host request's seq                 */
    uint32_t session_id;
    int64_t  start_at_us;
    uint8_t  n;
    uint8_t  node_id[RELAY_MAX_NODES];
    uint8_t  status[RELAY_MAX_NODES];
    uint32_t t0_ms;
} relay_sr_t;

/** A REC_START_ALL to 0xFF taken: the ready nodes that will answer. */
void relay_sr_begin(relay_sr_t *sr, uint8_t seq, uint32_t session_id,
                    int64_t start_at_us, const uint8_t *ids, size_t n,
                    uint32_t now_ms);

/**
 * A REC_START_ALL answer for a node (from the node or the receiver). A
 * node not in the list is added while there is room; a second answer for
 * a node is ignored. @return true if taken (active and seq matches).
 */
bool relay_sr_note(relay_sr_t *sr, uint8_t node_id, uint8_t seq,
                   uint8_t status);

/** True when active and every node answered, or RELAY_SR_WAIT_MS passed. */
bool relay_sr_complete(const relay_sr_t *sr, uint32_t now_ms);

/** ALL, NONE, SPLIT or INCOMPLETE from the answers so far. */
uint8_t relay_sr_outcome(const relay_sr_t *sr);

/** Pack R_START_RESULT. @return length (15 + 2 n). */
uint16_t relay_pack_start_result(const relay_sr_t *sr, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif /* RELAY_CORE_H */
