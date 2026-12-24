/**
 * @file    relay.h
 * @brief   USB relay between the host and the nodes (step R4,
 *          docs/relay_protocol.md).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef RELAY_H
#define RELAY_H

#include <stdint.h>

#include "central.h"

/** Counters since boot, for the status line. */
typedef struct
{
    uint32_t host_frames;       /**< Good envelopes from the host          */
    uint32_t host_bad;          /**< Dropped: bad COBS, length or CRC      */
    uint32_t to_node;           /**< Requests written to a node            */
    uint32_t relay_answers;     /**< Responses made by the receiver        */
    uint32_t events_forwarded;  /**< Node events sent to the host          */
    uint32_t preview_dropped;   /**< USB too slow: preview event dropped   */
    uint32_t bulk_dropped;      /**< USB stalled 5 s: bulk event dropped   */
    uint32_t responses_dropped; /**< USB stalled: node response dropped    */
} relay_stats_t;

/**
 * @brief  Start the USB device (relay and log ports) and the relay thread.
 *
 * @return 0, or a negative error code from the USB bring-up.
 */
int32_t relay_init(void);

/** The hooks central_init() needs to pass node frames to the relay. */
const central_cb_t *relay_central_cb(void);

/** Copy the counters. Ignored if stats is NULL. */
void relay_get_stats(relay_stats_t *stats);

#endif /* RELAY_H */
