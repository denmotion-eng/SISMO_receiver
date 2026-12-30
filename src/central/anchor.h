/**
 * @file    anchor.h
 * @brief   Connection anchor points from the SoftDevice Controller (step R6,
 *          sync method D, timesync.md section 2): for every connection
 *          event of every link, its event counter and its anchor time, on
 *          the controller clock (RTC0, us) as reported and mapped to the
 *          local clock (ts_local_us(), RTC1) that the receiver clock model
 *          runs on. As in the NCS sample conn_time_sync (central.c).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef ANCHOR_H
#define ANCHOR_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief  Read the controller-to-local clock offset, register for the
 *         vendor HCI events and enable the anchor point reports. Call
 *         after bt_enable() (the controller's RTC0 runs).
 * @return 0, or a negative error code.
 */
int32_t anchor_init(void);

/**
 * @brief  The latest anchor point of a link, on the local clock.
 * @param conn_index  bt_conn_index() of the link.
 * @return true and the values set; false if none was reported yet or the
 *         clock offset is not known.
 */
bool anchor_last(uint8_t conn_index, uint16_t *event_counter,
                 int64_t *local_us);

/** Drop a link's anchor (it disconnected: its counter means nothing to
 *  the next link on that index). */
void anchor_forget(uint8_t conn_index);

#endif /* ANCHOR_H */
