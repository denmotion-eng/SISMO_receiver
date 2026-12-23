/**
 * @file    heartbeat.h
 * @brief   Heartbeat LED (devicetree alias heartbeat-led).
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef HEARTBEAT_H
#define HEARTBEAT_H

#include <stdint.h>

/**
 * @brief  Configure the heartbeat LED GPIO, LED off.
 *
 * @return 0 on success, -ENODEV if the GPIO port is not ready, or the
 *         negative error code of the GPIO configuration.
 */
int32_t heartbeat_init(void);

/**
 * @brief  Advance the heartbeat by one tick and drive the LED.
 *
 * Call once per CONFIG_SISMO_HEARTBEAT_TICK_MS.
 *
 * @return 0 on success, or the negative error code of the GPIO write.
 */
int32_t heartbeat_tick(void);

#endif /* HEARTBEAT_H */
