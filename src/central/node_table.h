/**
 * @file    node_table.h
 * @brief   Node table logic with no Zephyr dependency (step R5): the node
 *          list kept in settings, the duplicate node IDs, the "seen once
 *          per scan" filter and the connection interval policy
 *          (docs/relay_protocol.md 4.4, 5 and 6). Host-tested on native_sim.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef NODE_TABLE_H
#define NODE_TABLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Connection slots (relay_protocol.md: up to 4 nodes at a time). */
#define NT_SLOTS            (4U)
/** Node list in settings (R_SET_NODES): up to 8 node_ids. */
#define NT_LIST_MAX         (8U)
/** Duplicates kept, and for how long after last seen (section 5). */
#define NT_DUP_MAX          (4U)
#define NT_DUP_KEEP_MS      (60000U)
/** Devices remembered per R_SCAN round. */
#define NT_SEEN_MAX         (16U)

/* Connection intervals, in units of 1.25 ms. */
/** Idle: the node's own preference, 15-30 ms. */
#define NT_ITV_IDLE_MIN     (12U)
#define NT_ITV_IDLE_MAX     (24U)
/** The other nodes while one downloads: 60 ms, so the download keeps
 *  most of the radio time (section 4.4). */
#define NT_ITV_OTHER        (48U)

/* ---- Node list (section 6, RP-4) --------------------------------------- */

typedef struct
{
    uint8_t count;
    uint8_t id[NT_LIST_MAX];
} nt_list_t;

/**
 * Set the list from count IDs. Each must be 1-254 and appear once.
 * @return 0, or -EINVAL (list unchanged).
 */
int32_t nt_list_set(nt_list_t *l, const uint8_t *ids, size_t count);

/** True if the receiver may connect to node_id: listed, or any 1-254
 *  when the list is empty. */
bool nt_list_allows(const nt_list_t *l, uint8_t node_id);

/** Stored form (settings): u8 count, then the IDs. @return its length. */
size_t nt_list_store(const nt_list_t *l, uint8_t *out, size_t cap);

/** From the stored form. @return 0, or -EINVAL (list left empty). */
int32_t nt_list_load(nt_list_t *l, const uint8_t *in, size_t len);

/* ---- Duplicate node IDs (section 6) ------------------------------------ */

typedef struct
{
    bool     used;
    uint8_t  node_id;
    uint8_t  addr[6];
    uint8_t  addr_type;
    uint32_t last_ms;
} nt_dup_t;

typedef struct
{
    nt_dup_t e[NT_DUP_MAX];
} nt_dups_t;

void nt_dups_init(nt_dups_t *d);

/** A node advertising an ID a connected node already has. Refreshes its
 *  entry, or adds it (replacing the oldest when full). */
void nt_dup_seen(nt_dups_t *d, uint8_t node_id, const uint8_t *addr,
                 uint8_t addr_type, uint32_t now_ms);

/** Forget duplicates not seen for NT_DUP_KEEP_MS. */
void nt_dup_expire(nt_dups_t *d, uint32_t now_ms);

/** Forget the duplicate at this address (it got connected). */
void nt_dup_forget(nt_dups_t *d, const uint8_t *addr, uint8_t addr_type);

/** Copy the entries in use. @return how many (at most cap). */
size_t nt_dup_list(const nt_dups_t *d, nt_dup_t *out, size_t cap);

/* ---- Seen once per scan (R_SCAN_RESULT, section 5) --------------------- */

typedef struct
{
    uint8_t addr[6];
    uint8_t addr_type;
} nt_seen_entry_t;

typedef struct
{
    uint32_t        count;
    uint32_t        next;     /* oldest entry, replaced when full */
    nt_seen_entry_t e[NT_SEEN_MAX];
} nt_seen_t;

/** Start a new scan: everything may be reported again. */
void nt_seen_reset(nt_seen_t *s);

/** True the first time an address is seen since the reset. */
bool nt_seen_first(nt_seen_t *s, const uint8_t *addr, uint8_t addr_type);

/* ---- Wheel check ------------------------------------------------------- */

#define NT_WHEEL_MAX 4U   /* 1 FL, 2 FR, 3 RL, 4 RR (node protocol); 0 unset */

/** A node of the set, as the wheel check sees it. */
typedef struct
{
    uint8_t node_id;
    uint8_t wheel;
} nt_wheel_t;

/**
 * Another node with the same wheel as node_id.
 * @param nodes  The other ready nodes (node_id's own entry is skipped).
 * @return The first other node_id set to that wheel; 0 if none, or if the
 *         wheel is unset or out of range (nothing to compare).
 */
uint8_t nt_wheel_clash(const nt_wheel_t *nodes, size_t count,
                       uint8_t node_id, uint8_t wheel);

/* ---- Connection interval policy (section 4.4) -------------------------- */

/**
 * A node asks for an interval (LL connection parameter request).
 * @param dl_node  Node downloading now, 0 if none.
 * @return true to accept it as asked; false to refuse it, because another
 *         node downloads and this one stays at NT_ITV_OTHER.
 */
bool nt_accept_param_req(uint8_t dl_node, uint8_t node_id);

/**
 * The interval the receiver asks of a node that is not downloading, when
 * a download starts (dl_node != 0) or ends (dl_node == 0).
 */
void nt_interval_for(uint8_t dl_node, uint16_t *min, uint16_t *max);

/* ---- Recording state and node sync (step R6, relay_protocol.md 7) ------ */

/** sync_state not read yet (R_GET_STATUS, R_NODE_STATE). */
#define NT_SYNC_UNKNOWN     (0xFFU)

/** GET_TIME response payload length (node protocol 1). */
#define NT_GET_TIME_LEN     (17U)

/** Nodes kept in the recording table: the node list's size. */
#define NT_REC_MAX          (NT_LIST_MAX)

/**
 * Which nodes record, by node_id. A node that disconnects keeps its entry:
 * it most likely records on to flash, and counts as recording until it
 * reconnects and says otherwise. Only recording nodes take an entry.
 */
typedef struct
{
    uint8_t id[NT_REC_MAX];   /**< 0: free */
} nt_rec_t;

void nt_rec_init(nt_rec_t *r);

/**
 * A node said whether it records.
 * @return true if "any node records" changed with it. A recording node
 *         that finds no free entry is not kept (more than NT_REC_MAX).
 */
bool nt_rec_set(nt_rec_t *r, uint8_t node_id, bool recording);

/** True if any node records (clock hold reason bit 0). */
bool nt_rec_any(const nt_rec_t *r);

/**
 * The recording state a node response tells, if it tells one: REC_STATUS
 * (state 1 recording or 2 waiting for start_at_us), REC_START and
 * REC_START_ALL (OK, or RECORDING: already recording), REC_STOP (OK, or
 * NOT_RECORDING).
 * @param payload  The response payload (after status).
 * @return true and *recording set; false if this response says nothing.
 */
bool nt_rec_from_response(uint8_t id, uint8_t status, const uint8_t *payload,
                          uint16_t len, bool *recording);

/**
 * GET_TIME response payload: i64 now_us, u8 sync_state, i32
 * last_correction_us, u32 ms_since_sync (node protocol.md 5.5); longer is
 * accepted (later fields).
 * @return true and the fields set; false if shorter than 17 bytes.
 */
bool nt_parse_get_time(const uint8_t *payload, uint16_t len, int64_t *now_us,
                       uint8_t *sync_state);

#ifdef __cplusplus
}
#endif

#endif /* NODE_TABLE_H */
