/**
 * @file    usb_device.h
 * @brief   USB device bring-up: relay port and log port (step R4).
 */

#ifndef USB_DEVICE_H
#define USB_DEVICE_H

#include <stdint.h>

/**
 * @brief  Register both CDC-ACM functions and enable the USB device.
 *
 * @return 0, or the negative error code of the first failing usbd call.
 */
int32_t usb_device_start(void);

#endif /* USB_DEVICE_H */
