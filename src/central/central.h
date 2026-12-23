/**
 * @file    central.h
 * @brief   BLE central of the SISMO nodes: scan, connect, set up the link,
 *          discover the SISMO service and subscribe (step R3: one node).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef CENTRAL_H
#define CENTRAL_H

#include <stdbool.h>
#include <stdint.h>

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
    uint32_t bad_frames;       /**< Bad length or CRC, any channel       */
} central_stats_t;

/**
 * @brief  Enable Bluetooth and start scanning for SISMO nodes.
 *
 * @return 0 on success, or the negative error code of bt_enable() or of
 *         the first scan start.
 */
int32_t central_init(void);

/**
 * @brief  Copy the counters.
 *
 * @param[out] stats  Filled in; ignored if NULL.
 */
void central_get_stats(central_stats_t *stats);

#endif /* CENTRAL_H */
