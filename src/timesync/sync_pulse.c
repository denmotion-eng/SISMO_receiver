/**
 * @file    sync_pulse.c
 * @brief   Bench sync pulse (TS-6). See sync_pulse.h.
 *
 * RTC1 (the kernel clock) user compare channel -> PPI -> GPIOTE OUT task
 * (toggle): the edge is at the compare tick, with no software in the path.
 * The local time of tick N is N * 1e6 / 32768 us, the base of ts_local_us()
 * (which floors it); the log gives the floor in us and the fraction in ns.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_nrf.h>
#include <zephyr/drivers/timer/nrf_rtc_timer.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <helpers/nrfx_gppi.h>
#include <nrfx_gpiote.h>

#include "sync_pulse.h"
#include "timesync.h"

LOG_MODULE_REGISTER(sync_pulse, LOG_LEVEL_INF);

#define SP_USER_NODE    DT_PATH(zephyr_user)

#if !DT_NODE_HAS_PROP(SP_USER_NODE, sync_pulse_gpios)
#error "zephyr,user sync-pulse-gpios is missing (boards/xiao_ble.overlay)"
#endif

#define SP_TICKS_PER_S  (32768ULL)
/* First edge this far ahead, then one a second. */
#define SP_LEAD_TICKS   (SP_TICKS_PER_S)

static const struct gpio_dt_spec s_pin =
    GPIO_DT_SPEC_GET(SP_USER_NODE, sync_pulse_gpios);

static int32_t          s_chan = -1;
static uint64_t         s_next;
static uint64_t         s_fired;      /* tick of the last edge (ISR)    */
static uint32_t         s_count;
static uint32_t         s_late;
static struct k_work    s_log_work;

static void prv_log_work(struct k_work *w)
{
    uint64_t tick;
    uint32_t n;
    int64_t  local;
    uint32_t frac_ns;
    int64_t  utc   = 0;
    uint8_t  epoch = 0U;
    uint8_t  flags = 0U;
    bool     on;
    unsigned int key;

    (void)w;
    key  = irq_lock();
    tick = s_fired;
    n    = s_count;
    irq_unlock(key);

    /* tick * 1e6 / 32768 = tick * 15625 / 512 */
    local   = (int64_t)((tick * 15625ULL) / 512ULL);
    frac_ns = (uint32_t)((((tick * 15625ULL) % 512ULL) * 1000ULL) / 512ULL);
    on      = ts_beacon(local, &utc, &epoch, &flags);
    LOG_INF("PULSE %u tick %llu local %lld frac %u ns utc %lld on %u "
            "epoch %u flags 0x%02x late %u",
            (unsigned int)n, (unsigned long long)tick, (long long)local,
            (unsigned int)frac_ns, (long long)utc, on ? 1U : 0U,
            (unsigned int)epoch, (unsigned int)flags, (unsigned int)s_late);
}

static void prv_fired(int32_t id, uint64_t expire_time, void *user_data)
{
    int rc;

    (void)id;
    (void)user_data;
    s_fired = expire_time;
    s_count++;
    (void)k_work_submit(&s_log_work);

    s_next = expire_time + SP_TICKS_PER_S;
    rc = z_nrf_rtc_timer_exact_set(s_chan, s_next, prv_fired, NULL);
    while (rc != 0)
    {
        /* Missed (should not happen a second ahead): next second. */
        s_late++;
        s_next += SP_TICKS_PER_S;
        rc = z_nrf_rtc_timer_exact_set(s_chan, s_next, prv_fired, NULL);
    }
}

int32_t sync_pulse_init(void)
{
    nrfx_gpiote_t      *gpiote;
    nrfx_gppi_handle_t  gppi;
    uint8_t             ch = 0U;
    uint32_t            abs_pin;
    int32_t             rc;
    const nrfx_gpiote_output_config_t out = NRFX_GPIOTE_DEFAULT_OUTPUT_CONFIG;
    nrfx_gpiote_task_config_t task;

    if (!gpio_is_ready_dt(&s_pin))
    {
        return -ENODEV;
    }
    gpiote = (nrfx_gpiote_t *)gpio_nrf_gpiote_by_port_get(s_pin.port);
    if (gpiote == NULL)
    {
        return -ENODEV;
    }
    abs_pin = NRF_GPIO_PIN_MAP(DT_PROP(DT_GPIO_CTLR(SP_USER_NODE,
                                                    sync_pulse_gpios), port),
                               s_pin.pin);

    rc = (int32_t)nrfx_gpiote_channel_alloc(gpiote, &ch);
    if (rc != 0)
    {
        return -ENOSPC;
    }
    task.task_ch  = ch;
    task.polarity = NRF_GPIOTE_POLARITY_TOGGLE;
    task.init_val = NRF_GPIOTE_INITIAL_VALUE_LOW;
    rc = (int32_t)nrfx_gpiote_output_configure(gpiote,
                                               (nrfx_gpiote_pin_t)abs_pin,
                                               &out, &task);
    if (rc != 0)
    {
        return -EIO;
    }
    nrfx_gpiote_out_task_enable(gpiote, (nrfx_gpiote_pin_t)abs_pin);

    s_chan = z_nrf_rtc_timer_chan_alloc();
    if (s_chan < 0)
    {
        return -ENOSPC;
    }
    rc = (int32_t)nrfx_gppi_conn_alloc(
        z_nrf_rtc_timer_compare_evt_address_get(s_chan),
        nrfx_gpiote_out_task_address_get(gpiote, (nrfx_gpiote_pin_t)abs_pin),
        &gppi);
    if (rc < 0)
    {
        return rc;
    }
    nrfx_gppi_conn_enable(gppi);

    k_work_init(&s_log_work, prv_log_work);
    s_next = z_nrf_rtc_timer_read() + SP_LEAD_TICKS;
    rc = z_nrf_rtc_timer_exact_set(s_chan, s_next, prv_fired, NULL);
    if (rc != 0)
    {
        return rc;
    }
    LOG_INF("sync pulse on P%u.%02u, RTC1 channel %d, one edge a second",
            (unsigned int)(abs_pin >> 5), (unsigned int)(abs_pin & 31U),
            (int)s_chan);
    /* The tick base must be the kernel's (ts_local_us()): check it. */
    LOG_INF("RTC1 counter %llu, kernel ticks %lld",
            (unsigned long long)z_nrf_rtc_timer_read(),
            (long long)k_uptime_ticks());
    return 0;
}
