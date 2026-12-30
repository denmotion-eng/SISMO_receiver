/**
 * @file    beacon.h
 * @brief   SYNC_BEACON with anchor times (step R6, sync method D,
 *          timesync.md sections 2, 6 and 7): the pure parts, host-tested.
 *
 * - Controller clock to local clock. The SoftDevice Controller gives anchor
 *   times on its clock (RTC0, us); the receiver clock model runs on the
 *   kernel's uptime (RTC1, ts_local_us()). Both count the same 32.768 kHz
 *   clock, so local ticks = controller ticks + D, D a constant. Its low 24
 *   bits come from reading both counters in the same tick; the rest from
 *   one anchor report, which arrives within milliseconds of its anchor.
 * - The 20-byte beacon payload (timesync.md section 6, decided TS-4).
 * - The schedule: one beacon a second per node, slot s at s x 250 ms past
 *   each whole second of uptime (TS-5).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef BEACON_H
#define BEACON_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** SYNC_BEACON payload length (20-byte form). */
#define BC_PAYLOAD_LEN      (20U)

/** flags bit 7: queue-time stamp (method B); clear for anchor beacons. */
#define BC_FLAG_QUEUE_TIME  (0x80U)

/** Beacon period and the offset between slots (TS-5 starting values). */
#define BC_PERIOD_MS        (1000)
#define BC_STAGGER_MS       (250)

/** The newest anchor of a link is used if at most this old (a report needs
 *  a packet received; at 30 ms one comes about every interval). */
#define BC_MAX_AGE_US       (1000000LL)
/** ...and not more than this in the future (rounding of the local clock,
 *  which reads in whole ticks of 30.5 us). */
#define BC_MIN_AGE_US       (-100LL)

/** RTC counter width (both RTCs are 24-bit). */
#define BC_RTC_BITS         (24U)

typedef struct
{
    int64_t  central_time_us;   /* receiver UTC at the anchor of event_counter */
    uint32_t beacon_seq;
    uint16_t event_counter;
    uint8_t  epoch;
    uint8_t  flags;
    uint32_t boot_id;
} bc_beacon_t;

/**
 * Resolve D (local ticks minus controller ticks).
 * @param d24          (local ticks - controller ticks) mod 2^24, read in
 *                     one tick.
 * @param ctrl_us      An anchor time on the controller clock.
 * @param local_now_us The local time when its report was handled (just
 *                     after the anchor).
 * @return D in ticks: the value equal to d24 mod 2^24 nearest to what the
 *         report's arrival suggests.
 */
int64_t bc_map_resolve(uint32_t d24, uint64_t ctrl_us, int64_t local_now_us);

/** A controller time in local us, given D in ticks. */
int64_t bc_ctrl_to_local_us(uint64_t ctrl_us, int64_t d_ticks);

/** Whether an anchor this old (now minus anchor, local us) is usable. */
bool bc_fresh(int64_t age_us);

/** Pack the 20-byte payload. out must hold BC_PAYLOAD_LEN bytes. */
void bc_pack(const bc_beacon_t *b, uint8_t *out);

/** Delay (ms, 1 to BC_PERIOD_MS) from uptime now_ms to slot's next beacon. */
int32_t bc_delay_ms(int64_t now_ms, uint8_t slot);

#ifdef __cplusplus
}
#endif

#endif /* BEACON_H */
