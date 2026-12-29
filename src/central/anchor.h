/**
 * @file    anchor.h
 * @brief   Connection anchor points from the SoftDevice Controller (step R6,
 *          sync method D, timesync.md section 2): for every connection
 *          event of every link, its event counter and its anchor time on
 *          the controller clock (RTC0 domain, us). As in the NCS sample
 *          conn_time_sync (central.c).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef ANCHOR_H
#define ANCHOR_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief  Register for the vendor HCI events and enable the anchor point
 *         reports. Call after bt_enable().
 * @return 0, or a negative error code.
 */
int32_t anchor_init(void);

/**
 * @brief  The latest anchor point of a link.
 * @param conn_index  bt_conn_index() of the link.
 * @return true and the values set; false if none was reported yet.
 */
bool anchor_last(uint8_t conn_index, uint16_t *event_counter,
                 uint64_t *anchor_us);

#endif /* ANCHOR_H */
