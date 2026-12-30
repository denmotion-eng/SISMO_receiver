/**
 * @file    timesync.h
 * @brief   The receiver clock in the firmware (step R6): rclock.c behind a
 *          mutex, the local time base, and the once-a-second tick.
 *
 * Local time base: the kernel's uptime, in us, 64-bit (RTC1 on the
 * nRF52840, 32,768 Hz, so about 31 us steps). RTC1 and the controller's
 * RTC0 run from the same 32.768 kHz clock, so they differ only by a fixed
 * offset: anchor times are mapped onto this base (anchor.c, beacon.h),
 * and the clock model stays on it. Safe to call from an ISR.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef TIMESYNC_H
#define TIMESYNC_H

#include <stdbool.h>
#include <stdint.h>

#include "rclock.h"

/** Start the clock (not set) and the tick. */
void ts_init(void);

/** The local time base now, us. ISR-safe. */
int64_t ts_local_us(void);

/** R_SET_TIME: see rc_set_time(). t_arr_us from ts_local_us(). */
rc_result_t ts_set_time(int64_t t_arr_us, int64_t utc_us, uint8_t mode,
                        const rc_gps_q_t *q, rc_set_rsp_t *rsp);

/** Any node records, or none any more (hold reason bit 0). From the
 *  central, on each change. Not from an ISR. */
void ts_set_recording(bool recording);

/** R_GET_TIME fields now. */
void ts_get_info(rc_info_t *out);

/** clock_state now (R_GET_STATUS). */
uint8_t ts_clock_state(void);

/**
 * @brief  SYNC_BEACON fields for a moment on the local clock (an anchor).
 * @return false while beacons are off (clock not locked yet, or stepped
 *         and not locked again); else utc_us, epoch and flags set.
 */
bool ts_beacon(int64_t t_us, int64_t *utc_us, uint8_t *epoch, uint8_t *flags);

#endif /* TIMESYNC_H */
