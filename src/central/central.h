/**
 * @file    central.h
 * @brief   BLE central of the SISMO nodes: scan, connect, set up the link,
 *          discover the SISMO service and subscribe (step R3: one node),
 *          and pass frames to and from the relay (step R4).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef CENTRAL_H
#define CENTRAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

/**
 * Hooks into the relay. All run in the Bluetooth host threads except
 * seq_busy, which runs on the system workqueue. Any may be NULL.
 */
typedef struct
{
    /** A node frame (not one of the receiver's own responses). */
    void (*frame)(uint8_t node_id, central_ch_t ch, const uint8_t *data,
                  uint16_t len);
    /** A link became ready (ready true) or a ready link ended. */
    void (*link)(uint8_t node_id, uint8_t slot, bool ready, uint8_t reason);
    /** True if the host has (id, seq) in flight to that node. */
    bool (*seq_busy)(uint8_t node_id, uint8_t id, uint8_t seq);
} central_cb_t;

/** Counters for the status line, since boot. */
typedef struct
{
    bool     ready;            /**< Link set up and subscribed           */
    uint8_t  node_id;          /**< Node on the link, 0 if none          */
    uint32_t connects;         /**< Links that reached "connected"       */
    uint32_t responses;        /**< Frames on Response                   */
    uint32_t preview_events;   /**< Frames on Preview                    */
    uint32_t preview_bytes;
    uint32_t preview_gaps;     /**< Events missing, from seq gaps        */
    uint32_t bulk_events;      /**< Frames on Bulk                       */
    uint32_t bulk_bytes;
    uint32_t bad_frames;       /**< Bad length, any channel              */
} central_stats_t;

/** One link, for R_GET_STATUS. */
typedef struct
{
    uint8_t  slot;
    uint8_t  node_id;
    uint8_t  link_state;       /**< CENTRAL_LS_*                         */
    uint8_t  bt_addr[6];       /**< Little-endian                        */
    uint8_t  bt_addr_type;     /**< 0 public, 1 random                   */
    int8_t   rssi_dbm;         /**< From the advertisement it was found by */
    uint16_t interval_1250us;
    uint8_t  phy;              /**< TX low nibble, RX high nibble        */
    uint16_t att_mtu;
} central_link_info_t;

/**
 * @brief  Enable Bluetooth and start scanning for SISMO nodes.
 *
 * @param cb  Relay hooks, kept by pointer; NULL for none.
 * @return 0 on success, or the negative error code of bt_enable() or of
 *         the first scan start.
 */
int32_t central_init(const central_cb_t *cb);

/**
 * @brief  Write a request frame to a ready node's Command characteristic
 *         (write without response).
 *
 * @return 0; -ENOENT if no ready node has this ID; -EBUSY if (id, seq)
 *         matches a request of the receiver's own in flight; -EINVAL for
 *         a bad length; another negative code if the write failed.
 */
int32_t central_send(uint8_t node_id, const uint8_t *frame, uint16_t len);

/** True if a node with this ID is ready. */
bool central_is_ready(uint8_t node_id);

/**
 * @brief  IDs of the ready nodes.
 *
 * @return how many were written to ids (at most cap).
 */
size_t central_ready_nodes(uint8_t *ids, size_t cap);

/**
 * @brief  The links that exist (connecting, setting up or ready).
 *
 * @return how many were written to out (at most cap).
 */
size_t central_links(central_link_info_t *out, size_t cap);

/**
 * @brief  Copy the counters.
 *
 * @param[out] stats  Filled in; ignored if NULL.
 */
void central_get_stats(central_stats_t *stats);

#endif /* CENTRAL_H */
