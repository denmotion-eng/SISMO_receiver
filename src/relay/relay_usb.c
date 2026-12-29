/**
 * @file    relay_usb.c
 * @brief   Byte transport of the relay port (step R4): the SISMO CDC-ACM
 *          UART (chosen sismo,relay-uart), a ring buffer each way.
 *
 * Adapted from SISMO_node src/transport/usb/usb_transport.c (commit
 * 80ccfcf). Changes from the node: several threads send (relay thread,
 * Bluetooth RX thread), so a mutex keeps each frame whole, and a frame goes
 * into the ring whole or not at all (relay_usb_send).
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/ring_buffer.h>

#include "relay_core.h"
#include "relay_usb.h"
#include "timesync.h"
#include "usb_device.h"

LOG_MODULE_REGISTER(relay_usb, LOG_LEVEL_INF);

#define RU_NODE         DT_CHOSEN(sismo_relay_uart)

#if !DT_NODE_HAS_STATUS_OKAY(RU_NODE)
#error "Devicetree chosen node sismo,relay-uart is missing or disabled"
#endif

/* RX: host requests are small. TX: 8 whole node events (500 wire bytes),
 * in front of the class's own FIFO (overlay). */
#define RU_RX_RING_SIZE     (1024U)
#define RU_TX_RING_SIZE     (4096U)
#define RU_ISR_CHUNK        (64U)

static const struct device *const s_dev = DEVICE_DT_GET(RU_NODE);

RING_BUF_DECLARE(s_rx_ring, RU_RX_RING_SIZE);
RING_BUF_DECLARE(s_tx_ring, RU_TX_RING_SIZE);

static K_SEM_DEFINE(s_tx_sem, 0, 1);
static K_MUTEX_DEFINE(s_tx_mutex);
static struct k_sem *s_rx_sem;

/* Arrival stamp of each 0x00 put into s_rx_ring (step R6). */
static struct k_spinlock s_stamp_lock;
static relay_stamp_t     s_stamp;

/* ---- Private helpers --------------------------------------------------- */

static void prv_isr(const struct device *dev, void *user)
{
    uint8_t          tmp[RU_ISR_CHUNK];
    uint8_t         *p;
    uint32_t         n;
    uint32_t         put;
    int64_t          t_us;
    k_spinlock_key_t key;
    int              rd;
    int              sent;

    (void)user;

    while ((uart_irq_update(dev) > 0) && (uart_irq_is_pending(dev) > 0))
    {
        if (uart_irq_rx_ready(dev) > 0)
        {
            rd = uart_fifo_read(dev, tmp, (int)sizeof(tmp));
            if (rd > 0)
            {
                /* A full ring drops bytes: the COBS stream resyncs. Only
                 * the bytes put get stamps, so the order stays exact. */
                t_us = ts_local_us();
                put  = ring_buf_put(&s_rx_ring, tmp, (uint32_t)rd);
                key  = k_spin_lock(&s_stamp_lock);
                relay_stamp_put(&s_stamp, tmp, (size_t)put, t_us);
                k_spin_unlock(&s_stamp_lock, key);
                if (s_rx_sem != NULL)
                {
                    k_sem_give(s_rx_sem);
                }
            }
        }

        if (uart_irq_tx_ready(dev) > 0)
        {
            n = ring_buf_get_claim(&s_tx_ring, &p, RU_TX_RING_SIZE);
            if (n == 0U)
            {
                uart_irq_tx_disable(dev);
            }
            else
            {
                sent = uart_fifo_fill(dev, p, (int)n);
                (void)ring_buf_get_finish(&s_tx_ring,
                                          (sent > 0) ? (uint32_t)sent : 0U);
            }
            k_sem_give(&s_tx_sem);
        }
    }
}

/* ---- Public API -------------------------------------------------------- */

int32_t relay_usb_init(struct k_sem *rx_sem)
{
    int rc;

    if (!device_is_ready(s_dev))
    {
        LOG_ERR("relay CDC-ACM UART not ready");
        return -ENODEV;
    }

    s_rx_sem = rx_sem;
    rc = uart_irq_callback_user_data_set(s_dev, prv_isr, NULL);
    if (rc != 0)
    {
        LOG_ERR("IRQ callback failed (%d)", rc);
        return (int32_t)rc;
    }
    uart_irq_rx_enable(s_dev);

    rc = (int)usb_device_start();
    if (rc != 0)
    {
        return (int32_t)rc;
    }
    LOG_INF("relay on %s", s_dev->name);

    return 0;
}

size_t relay_usb_read(uint8_t *buf, size_t cap)
{
    return (size_t)ring_buf_get(&s_rx_ring, buf, (uint32_t)cap);
}

bool relay_usb_zero_stamp(int64_t *t_us)
{
    k_spinlock_key_t key = k_spin_lock(&s_stamp_lock);
    bool             ok  = relay_stamp_take(&s_stamp, t_us);

    k_spin_unlock(&s_stamp_lock, key);
    return ok;
}

int32_t relay_usb_send(const uint8_t *buf, size_t len, k_timeout_t timeout)
{
    k_timepoint_t end = sys_timepoint_calc(timeout);
    int32_t       rc  = 0;
    uint32_t      put;

    if ((buf == NULL) || (len == 0U) || (len > RU_TX_RING_SIZE))
    {
        return -EINVAL;
    }
    if (k_mutex_lock(&s_tx_mutex, timeout) != 0)
    {
        return -EAGAIN;
    }
    /* Whole frame or nothing: wait for room, the ISR gives s_tx_sem each
     * time it moves bytes to the class FIFO. */
    while ((rc == 0) && (ring_buf_space_get(&s_tx_ring) < (uint32_t)len))
    {
        uart_irq_tx_enable(s_dev);
        if (k_sem_take(&s_tx_sem, sys_timepoint_timeout(end)) != 0)
        {
            rc = -EAGAIN;
        }
    }
    if (rc == 0)
    {
        put = ring_buf_put(&s_tx_ring, buf, (uint32_t)len);
        __ASSERT_NO_MSG(put == (uint32_t)len);
        (void)put;
        uart_irq_tx_enable(s_dev);
    }
    (void)k_mutex_unlock(&s_tx_mutex);
    return rc;
}
