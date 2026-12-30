/**
 * @file    sync_pulse.h
 * @brief   Bench sync pulse (R6 / node step 9d, TS-6): a pin edge once a
 *          second at an exact RTC1 tick, logged with the receiver's UTC of
 *          that tick. The node captures the edge with its sample timer and
 *          logs its own UTC of it; the difference is the real sync error.
 *
 * Bench only: CONFIG_SISMO_SYNC_PULSE (pulse.conf). Pin in devicetree
 * (zephyr,user sync-pulse-gpios).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef SYNC_PULSE_H
#define SYNC_PULSE_H

#include <stdint.h>

/** Start the pulse. 0 on success, negative errno otherwise. */
int32_t sync_pulse_init(void);

#endif /* SYNC_PULSE_H */
