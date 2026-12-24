/**
 * @file    usb_device.c
 * @brief   USB device bring-up: two CDC-ACM functions on one device (R4).
 *
 * Adapted from SISMO_node src/transport/usb/usb_device.c (commit 80ccfcf),
 * itself based on Zephyr's subsys/usb/device_next/app/cdc_acm_serial.c
 * (Copyright (c) 2024 Nordic Semiconductor ASA, Apache-2.0). Change from the
 * node: a second class, Zephyr's own CDC-ACM for the log port.
 *
 * Interfaces are numbered in registration order (relay_protocol.md 8):
 *   0-1  relay protocol: "sismo_cdc_0", SISMO copy of the class;
 *   2-3  text log:       "cdc_acm_0", Zephyr's class (board_cdc_acm_uart).
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/usbd.h>

#include "usb_device.h"

LOG_MODULE_REGISTER(usb_device, LOG_LEVEL_INF);

USBD_DEVICE_DEFINE(s_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
                   CONFIG_SISMO_USB_VID, CONFIG_SISMO_USB_PID);

USBD_DESC_LANG_DEFINE(s_lang);
USBD_DESC_MANUFACTURER_DEFINE(s_mfr, CONFIG_SISMO_USB_MANUFACTURER);
USBD_DESC_PRODUCT_DEFINE(s_product, CONFIG_SISMO_USB_PRODUCT);
/* Serial number from the chip's device ID. */
USBD_DESC_SERIAL_NUMBER_DEFINE(s_sn);
USBD_DESC_CONFIG_DEFINE(s_fs_cfg_desc, "FS Configuration");
USBD_CONFIGURATION_DEFINE(s_fs_config, 0U, CONFIG_SISMO_USB_MAX_POWER,
                          &s_fs_cfg_desc);

/* Relay first: it gets interfaces 0 and 1, the log 2 and 3. */
static const char *const s_classes[] = { "sismo_cdc_0", "cdc_acm_0" };

int32_t usb_device_start(void)
{
    struct usbd_desc_node *const descs[] = { &s_lang, &s_mfr, &s_product,
                                             &s_sn };
    size_t i;
    int    rc = 0;

    for (i = 0U; (i < ARRAY_SIZE(descs)) && (rc == 0); i++)
    {
        rc = usbd_add_descriptor(&s_usbd, descs[i]);
    }
    if (rc == 0)
    {
        rc = usbd_add_configuration(&s_usbd, USBD_SPEED_FS, &s_fs_config);
    }
    for (i = 0U; (i < ARRAY_SIZE(s_classes)) && (rc == 0); i++)
    {
        rc = usbd_register_class(&s_usbd, s_classes[i], USBD_SPEED_FS, 1U);
    }
    if (rc == 0)
    {
        /* Interface association: CDC ACM is a two-interface function. */
        rc = usbd_device_set_code_triple(&s_usbd, USBD_SPEED_FS,
                                         USB_BCC_MISCELLANEOUS, 0x02U, 0x01U);
    }
    if (rc == 0)
    {
        rc = usbd_init(&s_usbd);
    }
    if (rc == 0)
    {
        rc = usbd_enable(&s_usbd);
    }
    if (rc != 0)
    {
        LOG_ERR("USB device start failed (%d)", rc);
    }

    return (int32_t)rc;
}
