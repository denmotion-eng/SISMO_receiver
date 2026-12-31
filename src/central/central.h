/**
 * @file    central.h
 * @brief   BLE central of the SISMO nodes: scan, connect, set up the link,
 *          discover the SISMO service and subscribe (step R3), frames to
 *          and from the relay (R4), up to 4 nodes, node list, R_SCAN and
 *          the interval policy (R5), the polls of REC_STATUS and GET_TIME
 *          (R6), bonding first in the link set-up (R8).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef CENTRAL_H
#define CENTRAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "node_table.h"
#include "pair_policy.h"

/** Notification channels of the SISMO service. */
typedef enum
{
    CENTRAL_CH_RESPONSE = 0,
    CENTRAL_CH_PREVIEW  = 1,
    CENTRAL_CH_BULK     = 2,
    CENTRAL_CH_COUNT    = 3
} central_ch_t;

/** Link states as R_GET_STATUS reports them (relay_protocol.md 5). */
#define CENTRAL_LS_CONNECTING   (0U)
#define CENTRAL_LS_SETUP        (1U)
#define CENTRAL_LS_READY        (2U)

/** Link security (step R8; the node's BOND_LIST link_security). */
#define CENTRAL_SEC_NONE        (0U)
#define CENTRAL_SEC_ENCRYPTED   (1U)
#define CENTRAL_SEC_BONDED      (2U)

/** A SISMO advertiser seen during R_SCAN (R_SCAN_RESULT). */
typedef struct
{
    uint8_t        bt_addr[6];
    uint8_t        bt_addr_type;   /**< 0 public, 1 random */
    int8_t         rssi_dbm;
    uint8_t        node_id;        /**< 0 if the name is "SISMO" */
    uint8_t        flags;          /**< RELAY_SCAN_F_* bits */
    const uint8_t *name;
    size_t         name_len;
} central_scan_result_t;

/**
 * Hooks into the relay. frame, link and scan_result run in the Bluetooth
 * host threads; seq_busy on the system workqueue. Any may be NULL.
 */
typedef struct
{
    /** A node frame (not one of the receiver's own responses). */
    void (*frame)(uint8_t node_id, central_ch_t ch, const uint8_t *data,
                  uint16_t len);
    /** A link finished setting up (ready true; wheel from GET_IDENTITY,
     *  sync_state from GET_TIME), a ready link's sync_state changed
     *  (ready true again, step R6), a ready link ended (HCI reason;
     *  sync_state NT_SYNC_UNKNOWN), or a link in its set-up ended with a
     *  pairing error (step R8: pair_error not 0). security: CENTRAL_SEC_*;
     *  pair_error: 0, the Zephyr bt_security_err, or PP_ERR_NO_CONN. */
    void (*link)(uint8_t node_id, uint8_t slot, bool ready, uint8_t reason,
                 uint8_t wheel, uint8_t sync_state, uint8_t security,
                 uint8_t pair_error);
    /** True if the host has (id, seq) in flight to that node. */
    bool (*seq_busy)(uint8_t node_id, uint8_t id, uint8_t seq);
    /** R_SCAN: a SISMO advertiser, once per scan. */
    void (*scan_result)(const central_scan_result_t *r);
} central_cb_t;

/** Counters of one link, since it connected. */
typedef struct
{
    bool     ready;            /**< Set up and subscribed                */
    uint8_t  node_id;
    uint32_t responses;        /**< Frames on Response                   */
    uint32_t preview_events;   /**< Frames on Preview                    */
    uint32_t preview_bytes;
    uint32_t preview_gaps;     /**< Events missing, from seq gaps        */
    uint32_t bulk_events;      /**< Frames on Bulk                       */
    uint32_t bulk_bytes;
    uint32_t bad_frames;       /**< Bad length, any channel              */
    uint32_t beacons;          /**< SYNC_BEACON sent                     */
    uint32_t beacon_skips;     /**< Due but not sent (old anchor, write)  */
} central_stats_t;

/** One link, for R_GET_STATUS. */
typedef struct
{
    uint8_t  slot;
    uint8_t  node_id;
    uint8_t  wheel;            /**< From GET_IDENTITY, 0 until known     */
    uint8_t  link_state;       /**< CENTRAL_LS_*                         */
    uint8_t  bt_addr[6];       /**< Little-endian                        */
    uint8_t  bt_addr_type;     /**< 0 public, 1 random                   */
    int8_t   rssi_dbm;         /**< Read from the link (ready), else from
                                    the advertisement it was found by    */
    uint16_t interval_1250us;
    uint8_t  phy;              /**< TX low nibble, RX high nibble        */
    uint16_t att_mtu;
    uint8_t  sync_state;       /**< Node GET_TIME, NT_SYNC_UNKNOWN until
                                    read (polled every 2 s, step R6)     */
    uint8_t  security;         /**< CENTRAL_SEC_* (step R8)              */
} central_link_info_t;

/** One of the receiver's bonds (R_GET_BONDS, step R8). */
typedef struct
{
    uint8_t bt_addr[6];        /**< Little-endian                        */
    uint8_t bt_addr_type;      /**< 0 public, 1 random                   */
    uint8_t node_id;           /**< Last seen at the address, 0 unknown  */
} central_bond_t;

/** A ready node's clock, as the receiver last read it (R7, RP-14). */
typedef struct
{
    uint8_t  node_id;
    uint8_t  sync_state;       /**< Node GET_TIME, NT_SYNC_UNKNOWN until read */
    uint8_t  proto_ver;        /**< GET_VERSION protocol_version, 0 unknown */
    uint32_t time_answers;     /**< GET_TIME answers read on this link      */
} central_time_t;

/**
 * @brief  Load the node list from settings, enable Bluetooth and start
 *         scanning for SISMO nodes.
 *
 * @param cb  Relay hooks, kept by pointer; NULL for none.
 * @return 0, or the negative error code of bt_enable().
 */
int32_t central_init(const central_cb_t *cb);

/** Largest request frame central_send() takes: the node's Command
 *  characteristic, ATT MTU 498 - 3 (SISMO_node step 10b-3; 64 before). */
#define CENTRAL_SEND_MAX        (495U)

/**
 * @brief  Write a request frame to a ready node's Command characteristic
 *         (write without response).
 *
 * @return 0; -ENOENT if no ready node has this ID; -EBUSY if (id, seq)
 *         matches a request of the receiver's own in flight; -EMSGSIZE if
 *         the frame does not fit this link's ATT MTU; -EINVAL for a bad
 *         length; another negative code if the write failed.
 */
int32_t central_send(uint8_t node_id, const uint8_t *frame, uint16_t len);

/** True if a node with this ID is ready. */
bool central_is_ready(uint8_t node_id);

/** IDs of the ready nodes. @return how many (at most cap). */
size_t central_ready_nodes(uint8_t *ids, size_t cap);

/** The links that exist (connecting, setting up or ready), with a fresh
 *  RSSI for ready links. Not from a Bluetooth callback. @return count. */
size_t central_links(central_link_info_t *out, size_t cap);

/**
 * @brief  Read GET_TIME from every ready node now, instead of at its next
 *         poll (the REC_START_ALL check, RP-14). A request of the receiver's
 *         own in flight finishes first. Each answer counts in time_answers.
 */
void central_time_refresh(void);

/** The ready nodes' clocks, without radio calls. @return count. */
size_t central_time_view(central_time_t *out, size_t cap);

/** Copy one slot's counters. @return false if the slot is free. */
bool central_get_stats(uint8_t slot, central_stats_t *stats);

/** Links that reached "connected" since boot. */
uint32_t central_connect_count(void);

/** Node list (R_GET_NODES). */
void central_get_nodes(nt_list_t *list);

/**
 * @brief  Set and save the node list (R_SET_NODES); connected nodes no
 *         longer allowed are disconnected.
 *
 * @return 0, -EINVAL for a bad list, or the settings error (list
 *         unchanged).
 */
int32_t central_set_nodes(const uint8_t *ids, size_t count);

/** R_SCAN: scan for duration_s seconds (0 stops). */
void central_scan(uint16_t duration_s);

/** True while the receiver scans (R_SCAN or looking for a node). */
bool central_scanning(void);

/** Duplicate node IDs seen (section 6). @return how many (at most cap). */
size_t central_dups(nt_dup_t *out, size_t cap);

/** Nodes in their 60 s back-off after a refusal (step R8). @return count. */
size_t central_refused(pp_refused_t *out, size_t cap);

/** The receiver's bonds (step R8). @return how many (at most cap). */
size_t central_bonds(central_bond_t *out, size_t cap);

/**
 * @brief  Delete the receiver's bond with a node and disconnect it
 *         (R_UNPAIR, step R8); its back-off ends too, so it pairs again at
 *         its next connection if its pairing window is open.
 *
 * @param addr  Little-endian address; ignored for every bond.
 * @param type  0 public, 1 random, PP_UNPAIR_ALL every bond.
 * @param left  Bonds left.
 * @return 0, -ENOENT if no bond has this address, or the settings error.
 */
int32_t central_unpair(const uint8_t *addr, uint8_t type, uint8_t *left);

/**
 * @brief  The node downloading now (0: none). The other nodes get a longer
 *         interval while it runs, and scanning pauses.
 */
void central_set_download(uint8_t node_id);

/**
 * @brief  Before a reboot: stop scanning and connecting, close every link
 *         (reason 0x15, so the nodes advertise again at once instead of after
 *         their supervision timeout) and wait up to 500 ms for them to close.
 *         Blocks; not from the BT RX thread.
 */
void central_stop(void);

#endif /* CENTRAL_H */
