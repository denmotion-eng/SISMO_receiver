/**
 * @file    relay_usb.h
 * @brief   Byte transport of the relay port (step R4).
 */

#ifndef RELAY_USB_H
#define RELAY_USB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>

/**
 * @brief  Set up the relay port and start the USB device (both ports).
 *
 * @param rx_sem  Given each time bytes arrive from the host.
 * @return 0, or a negative error code.
 */
int32_t relay_usb_init(struct k_sem *rx_sem);

/** Take up to cap received bytes. @return bytes copied. */
size_t relay_usb_read(uint8_t *buf, size_t cap);

/**
 * @brief  Call for each 0x00 byte taken by relay_usb_read(), in order: its
 *         arrival time (ts_local_us() in the USB ISR), step R6.
 *
 * @return true and *t_us set, or false if the stamp was lost.
 */
bool relay_usb_zero_stamp(int64_t *t_us);

/**
 * @brief  Queue one whole wire frame for the host, or none of it.
 *
 * @param timeout  How long to wait for room (K_NO_WAIT: drop at once).
 * @return 0, -EAGAIN if no room in time, -EINVAL if len is 0 or larger
 *         than the ring.
 */
int32_t relay_usb_send(const uint8_t *buf, size_t len, k_timeout_t timeout);

#endif /* RELAY_USB_H */
