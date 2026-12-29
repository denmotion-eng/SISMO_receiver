/**
 * @file    rclock.c
 * @brief   Receiver clock tuned from GPS (step R6). See rclock.h.
 *
 * Loop: a second-order PLL on the lower-envelope offset e (us), one point
 * per RC_ENV_N samples, critically damped with time constant tau:
 *     freq  -= e * dt / tau^2        (integrator: the crystal's rate)
 *     phase  = -2 * e / tau          (proportional, capped by the slew)
 *     rate   = freq + phase
 * In ppb with e in us and dt in s: e * dt * 1000 / tau^2 and
 * 2000 * e / tau.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <stddef.h>
#include <string.h>

#include "rclock.h"

#define RC_PPB          (1000000000LL)
#define RC_US_PER_S     (1000000LL)
#define RC_US_PER_MS    (1000LL)

/* ---- Small helpers ------------------------------------------------------ */

static int64_t prv_abs64(int64_t v)
{
    return (v < 0) ? -v : v;
}

static int32_t prv_clamp32(int64_t v, int64_t lim)
{
    int64_t r = v;

    if (r > lim)
    {
        r = lim;
    }
    else if (r < -lim)
    {
        r = -lim;
    }
    else
    {
        /* in range */
    }
    return (int32_t)r;
}

/* dt * ppb / 1e9 without overflow for any dt (split into whole seconds of
 * 1e9 us and the rest). */
static int64_t prv_scale(int64_t dt, int32_t ppb)
{
    int64_t q = dt / RC_PPB;
    int64_t r = dt % RC_PPB;

    return (q * (int64_t)ppb) + ((r * (int64_t)ppb) / RC_PPB);
}

/* ---- Model -------------------------------------------------------------- */

static int64_t prv_utc(const rc_clock_t *c, int64_t t)
{
    int64_t dt = t - c->t0_us;

    return c->u0_us + dt + prv_scale(dt, c->rate_ppb);
}

/* New rate from controller time t on, with no jump: re-base at t first. */
static void prv_set_rate(rc_clock_t *c, int64_t t, int32_t ppb)
{
    c->u0_us    = prv_utc(c, t);
    c->t0_us    = t;
    c->rate_ppb = ppb;
}

/* Step: from controller time t, the clock reads utc. */
static void prv_step(rc_clock_t *c, int64_t t, int64_t utc)
{
    c->u0_us = utc;
    c->t0_us = t;
}

/* ---- Filters ------------------------------------------------------------ */

/*
 * Two filters on the usable GPS samples:
 * - the lower envelope: the smallest offset of each group of RC_ENV_N
 *   samples (USB and host delays only add time), one point per group;
 * - the point ring: the mean of the last RC_PTS envelope points (about
 *   50 s), the "filtered offset" every check uses (lock, loss of lock,
 *   leaving hold). One envelope point still scatters by hundreds of us
 *   with NAV-PVT and USB delays; the mean of 10 by far less.
 */

static void prv_filters_reset(rc_clock_t *c)
{
    c->grp_n     = 0U;
    c->pt_n      = 0U;
    c->pt_next   = 0U;
    c->acq_n     = 0U;
    c->have_pt   = false;
    c->have_move = false;
}

static void prv_pt_push(rc_clock_t *c, int64_t e)
{
    c->pt_e[c->pt_next] = e;
    c->pt_next = (c->pt_next + 1U) % RC_PTS;
    if (c->pt_n < RC_PTS)
    {
        c->pt_n++;
    }
}

/* Mean of the point ring; 0 when empty. */
static int64_t prv_pt_mean(const rc_clock_t *c)
{
    int64_t  sum = 0;
    uint32_t i;

    if (c->pt_n == 0U)
    {
        return 0;
    }
    for (i = 0U; i < c->pt_n; i++)
    {
        sum += c->pt_e[i];
    }
    return sum / (int64_t)c->pt_n;
}

/* ---- Loop --------------------------------------------------------------- */

static void prv_start_lock(rc_clock_t *c, int64_t t)
{
    c->acquiring = false;
    c->have_pt   = false;
    c->have_move = false;
    c->pt_n      = 0U;
    c->pt_next   = 0U;
    c->ref_t     = t;
    c->ref_freq  = c->freq_ppb;
}

/* Least-squares line through the acquire points; then step to it and set
 * the rate at once (no beacons yet, so a step is allowed). */
static void prv_acquire_fit(rc_clock_t *c, int64_t t_now)
{
    int64_t  n   = (int64_t)c->acq_n;
    int64_t  sx  = 0;
    int64_t  sy  = 0;
    int64_t  sxx = 0;
    int64_t  sxy = 0;
    int64_t  den;
    int64_t  slope_ppb = 0;
    int64_t  x;
    int64_t  y;
    int64_t  off_now;
    uint32_t i;

    for (i = 0U; i < c->acq_n; i++)
    {
        x    = (c->acq_t[i] - c->acq_t0) / RC_US_PER_MS;   /* ms */
        y    = c->acq_off[i];                              /* us */
        sx  += x;
        sy  += y;
        sxx += x * x;
        sxy += x * y;
    }
    den = (n * sxx) - (sx * sx);
    if (den != 0)
    {
        /* us per ms = 1e-3, so ppb = slope * 1e6. */
        slope_ppb = (((n * sxy) - (sx * sy)) * 1000000LL) / den;
    }
    /* Offset of the line at t_now: mean + slope * (x_now - mean x), with
     * the slope in us per ms = ppb / 1e6. */
    x       = (t_now - c->acq_t0) / RC_US_PER_MS;
    off_now = ((sy * 1000000LL) + (slope_ppb * ((x * n) - sx))) /
              (n * 1000000LL);

    /* Offset grows at slope: the clock runs that much fast. */
    c->freq_ppb = prv_clamp32((int64_t)c->rate_ppb - slope_ppb,
                              RC_RATE_MAX_PPB);
    prv_step(c, t_now, prv_utc(c, t_now) - off_now);
    c->rate_ppb = c->freq_ppb;
    prv_start_lock(c, t_now);
}

static void prv_update_hold(rc_clock_t *c, int64_t t);

/* PI update from one envelope point (offset e, taken at controller time
 * t), in lock or track. The new rate applies from now (t_now): re-basing
 * at t, in the past, would rewrite the clock since then and jump. */
static void prv_loop_point(rc_clock_t *c, int64_t t_now, int64_t t,
                           int64_t e)
{
    int64_t tau  = (c->state == RC_ST_LOCKED) ? RC_TAU_TRACK_S : RC_TAU_LOCK_S;
    int64_t slew = (c->state == RC_ST_LOCKED) ? RC_SLEW_TRACK_PPB :
                   RC_SLEW_LOCK_PPB;
    int64_t dt_s = RC_ENV_N;   /* nominal: one sample a second */
    int64_t freq;
    int32_t phase;

    if (c->have_pt)
    {
        dt_s = (t - c->last_pt_t + (RC_US_PER_S / 2)) / RC_US_PER_S;
        if (dt_s < 1)
        {
            dt_s = 1;
        }
        if (dt_s > (4 * tau))
        {
            dt_s = 4 * tau;   /* after a gap: no huge integrator kick */
        }
    }
    c->have_pt   = true;
    c->last_pt_t = t;

    freq  = (int64_t)c->freq_ppb - ((e * dt_s * 1000LL) / (tau * tau));
    c->freq_ppb = prv_clamp32(freq, RC_RATE_MAX_PPB);
    phase = prv_clamp32(-(2000LL * e) / tau, slew);
    prv_set_rate(c, t_now, prv_clamp32((int64_t)c->freq_ppb + phase,
                                       (int64_t)RC_RATE_MAX_PPB + slew));

    /* Lock criterion (lock phase only): filtered offset small, and the
     * rate estimate settled over RC_LOCK_WIN_US. */
    if (c->state == RC_ST_LOCKING)
    {
        if ((t - c->ref_t) >= RC_LOCK_WIN_US)
        {
            c->last_move_ppb = (int32_t)prv_abs64((int64_t)c->freq_ppb -
                                                  (int64_t)c->ref_freq);
            c->have_move     = true;
            c->ref_t         = t;
            c->ref_freq      = c->freq_ppb;
        }
        if ((c->pt_n >= RC_PTS) &&
            (prv_abs64(prv_pt_mean(c)) < RC_LOCK_ERR_US) &&
            c->have_move && (c->last_move_ppb < RC_LOCK_RATE_PPB))
        {
            c->state   = RC_ST_LOCKED;
            c->beacons = true;
            /* A node already recording: hold at once (bit 0). */
            prv_update_hold(c, t_now);
        }
    }
}

/* Re-lock with no node recording: slew, or a step if too far (nodes then
 * drop their sync: new epoch). */
static void prv_relock(rc_clock_t *c, int64_t t, int64_t e)
{
    if (prv_abs64(e) > RC_STEP_US)
    {
        prv_step(c, t, prv_utc(c, t) - e);
        c->epoch++;
        /* As after a first step: the nodes never follow a clock being
         * tuned, so no beacons until locked again (decided 2026-12-29). A
         * slew keeps them: the nodes stay synced and follow. */
        c->beacons = false;
    }
    c->state = RC_ST_LOCKING;
    prv_filters_reset(c);
    prv_start_lock(c, t);
}

/* Loss of lock (RP-10), on each new envelope point once beacons run:
 * locked or holding only (not while re-locking, which it would restart
 * over and over). Returns true if it re-locked. */
static bool prv_tolerance(rc_clock_t *c, int64_t t)
{
    int64_t m;

    if (!c->beacons || (c->state == RC_ST_LOCKING) || (c->pt_n < RC_PTS))
    {
        return false;
    }
    m = prv_pt_mean(c);
    if (prv_abs64(m) <= RC_E_MAX_US)
    {
        c->hold &= (uint8_t)~RC_HOLD_OUT_OF_TOL;   /* back under E_max */
        return false;
    }
    if ((c->hold & RC_HOLD_RECORDING) != 0U)
    {
        c->hold |= RC_HOLD_OUT_OF_TOL;   /* while recording: a flag only */
        return false;
    }
    /* The mean says it is off; the latest point says by how much (a mean
     * of 10 dilutes a jump to a tenth, which would slew instead of step). */
    prv_relock(c, t, c->pt_e[(c->pt_next + RC_PTS - 1U) % RC_PTS]);
    return true;
}

/* A usable sample while GPS is trusted: lower envelope, then per point the
 * ring, the tolerance check and, unless holding, the loop. Returns true if
 * the sample went into the loop. */
static bool prv_feed(rc_clock_t *c, int64_t t, int64_t off)
{
    if ((c->grp_n == 0U) || (off < c->grp_min))
    {
        c->grp_min = off;
        c->grp_t   = t;
    }
    c->grp_n++;
    if (c->grp_n < RC_ENV_N)
    {
        return (c->state != RC_ST_HOLDING);
    }
    c->grp_n = 0U;

    if (c->acquiring)
    {
        if (c->acq_n == 0U)
        {
            c->acq_t0 = c->grp_t;
        }
        if (c->acq_n < RC_ACQ_PTS_MAX)
        {
            c->acq_t[c->acq_n]   = c->grp_t;
            c->acq_off[c->acq_n] = c->grp_min;
            c->acq_n++;
        }
        if (((t - c->acq_t0) >= RC_ACQ_US) && (c->acq_n >= 3U))
        {
            prv_acquire_fit(c, t);
        }
        return true;
    }

    prv_pt_push(c, c->grp_min);
    if (prv_tolerance(c, t))
    {
        return true;   /* re-locked: corrected */
    }
    if (c->state == RC_ST_HOLDING)
    {
        return false;  /* measured only */
    }
    prv_loop_point(c, t, c->grp_t, c->grp_min);
    return true;
}

/* ---- Holding ------------------------------------------------------------ */

/* Enter or leave holding after a change of the hold reasons. */
static void prv_update_hold(rc_clock_t *c, int64_t t)
{
    int64_t m;

    if ((c->state == RC_ST_LOCKED) && (c->hold != 0U))
    {
        c->state      = RC_ST_HOLDING;
        c->max_offset = 0;
        c->grp_n      = 0U;
        prv_set_rate(c, t, c->freq_ppb);   /* run on at the crystal rate */
    }
    else if ((c->state == RC_ST_HOLDING) && (c->hold == 0U))
    {
        /* Back to locked, catching up by slew; too far for it: a step
         * (allowed: no node records any more), then lock again with the
         * beacons off, as any automatic step. */
        m = prv_pt_mean(c);
        if (prv_abs64(m) > RC_STEP_US)
        {
            prv_relock(c, t, m);
        }
        else
        {
            c->state   = RC_ST_LOCKED;
            c->grp_n   = 0U;
            c->have_pt = false;
        }
    }
    else
    {
        /* no change */
    }
}

/* ---- Public ------------------------------------------------------------- */

void rc_init(rc_clock_t *c)
{
    if (c == NULL)
    {
        return;
    }
    (void)memset(c, 0, sizeof(*c));
    c->state  = RC_ST_NOT_SET;
    c->source = RC_SRC_NONE;
    c->last_q = RC_Q_NOT_USABLE;
}

int64_t rc_utc(const rc_clock_t *c, int64_t t_us)
{
    return ((c != NULL) && c->set) ? prv_utc(c, t_us) : 0;
}

uint8_t rc_grade(const rc_gps_q_t *q)
{
    uint8_t g = RC_Q_NOT_USABLE;
    bool    base;

    if (q == NULL)
    {
        return g;
    }
    base = ((q->gps_flags & RC_GF_ALL) == RC_GF_ALL) &&
           ((q->fix_type == RC_FIX_3D) || (q->fix_type == RC_FIX_GNSS_DR));
    if (base && (q->num_sv >= RC_Q_GOOD_SV) &&
        (q->t_acc_ns <= RC_Q_GOOD_TACC_NS))
    {
        g = RC_Q_GOOD;
    }
    else if (base && (q->num_sv >= RC_Q_USABLE_SV) &&
             (q->t_acc_ns <= RC_Q_USABLE_TACC_NS))
    {
        g = RC_Q_USABLE;
    }
    else
    {
        /* not usable */
    }
    return g;
}

/* Grade a GPS sample and keep the counters that every mode 0 or 1 sample
 * updates, whatever the state. */
static uint8_t prv_count_sample(rc_clock_t *c, int64_t t, const rc_gps_q_t *q)
{
    uint8_t g = rc_grade(q);

    c->last_q = g;
    if (g == RC_Q_GOOD)
    {
        if (c->good_run < 255U)
        {
            c->good_run++;
        }
    }
    else
    {
        c->good_run = 0U;
    }
    if (g != RC_Q_NOT_USABLE)
    {
        c->have_valid   = true;
        c->last_valid_t = t;
    }
    return g;
}

static void prv_gps_sample(rc_clock_t *c, int64_t t, int64_t off, uint8_t g,
                           rc_set_rsp_t *rsp)
{
    bool running = (c->source == RC_SRC_GPS) &&
                   ((c->state == RC_ST_LOCKING) ||
                    (c->state == RC_ST_LOCKED) ||
                    (c->state == RC_ST_HOLDING));

    if (!running)
    {
        if ((c->state == RC_ST_FREE) &&
            (prv_abs64(off) > prv_abs64(c->max_offset)))
        {
            c->max_offset = off;
        }
        return;   /* not set: counted only; free-running: measured only */
    }

    /* GPS lost ends only after M good samples in a row. */
    if (((c->hold & RC_HOLD_GPS_LOST) != 0U) && (c->good_run >= RC_GOOD_RUN_M))
    {
        c->hold &= (uint8_t)~RC_HOLD_GPS_LOST;
        prv_update_hold(c, t);
    }

    if (g == RC_Q_NOT_USABLE)
    {
        return;   /* measured and logged, never applied */
    }

    if ((c->state == RC_ST_HOLDING) &&
        (prv_abs64(off) > prv_abs64(c->max_offset)))
    {
        c->max_offset = off;   /* for the session log (RP-11) */
    }
    if ((c->hold & RC_HOLD_GPS_LOST) != 0U)
    {
        return;   /* GPS not trusted again yet: measured only */
    }
    if (prv_feed(c, t, off) && (c->state != RC_ST_HOLDING))
    {
        rsp->applied = 1U;
    }
}

rc_result_t rc_set_time(rc_clock_t *c, int64_t t_arr_us, int64_t utc_us,
                        uint8_t mode, const rc_gps_q_t *q, rc_set_rsp_t *rsp)
{
    static const rc_gps_q_t none = { 0U, 0U, 0U, 0U };
    rc_set_rsp_t dummy;
    int64_t      off = 0;
    uint8_t      g   = RC_Q_NOT_USABLE;
    bool         rec;

    if (c == NULL)
    {
        return RC_E_PARAM;
    }
    if (rsp == NULL)
    {
        rsp = &dummy;
    }
    if (q == NULL)
    {
        q = &none;
    }
    (void)memset(rsp, 0, sizeof(*rsp));
    if (mode > RC_MODE_HOST)
    {
        return RC_E_PARAM;
    }

    if (c->set)
    {
        off = prv_utc(c, t_arr_us) - utc_us;
        c->last_offset = off;
    }
    rsp->offset_us = prv_clamp32(off, (int64_t)INT32_MAX);
    if (mode != RC_MODE_HOST)
    {
        g = prv_count_sample(c, t_arr_us, q);
    }
    rsp->gps_quality = g;
    rec = ((c->hold & RC_HOLD_RECORDING) != 0U);

    if (mode == RC_MODE_GPS_SAMPLE)
    {
        prv_gps_sample(c, t_arr_us, off, g, rsp);
        return RC_OK;
    }
    /* While a node records (relay_protocol.md 5, R_SET_TIME): mode 0 only
     * before beacons start, mode 2 only while not set. Until then no node
     * follows the receiver's clock, so a step disturbs nothing. */
    if (rec && (((mode == RC_MODE_STEP_GPS) && c->beacons) ||
                ((mode == RC_MODE_HOST) && c->set)))
    {
        return RC_E_RECORDING;
    }
    if ((mode == RC_MODE_STEP_GPS) &&
        ((g != RC_Q_GOOD) || (c->good_run <= RC_GOOD_RUN_M)))
    {
        return RC_E_GPS_NOT_READY;   /* this one and M before it good */
    }

    /* Step: mode 0 to GPS (then acquire), mode 2 to the host clock. */
    if (c->beacons)
    {
        c->epoch++;   /* nodes drop their sync */
    }
    c->set = true;
    prv_step(c, t_arr_us, utc_us);
    prv_filters_reset(c);
    /* A node still recording keeps bit 0: once locked, the clock holds. */
    c->hold      &= RC_HOLD_RECORDING;
    c->max_offset = 0;
    if (mode == RC_MODE_STEP_GPS)
    {
        c->rate_ppb  = c->freq_ppb;   /* keep a crystal estimate if any */
        c->state     = RC_ST_LOCKING;
        c->source    = RC_SRC_GPS;
        c->acquiring = true;
        c->beacons   = false;         /* until the first lock */
    }
    else
    {
        c->rate_ppb  = 0;
        c->freq_ppb  = 0;
        c->state     = RC_ST_FREE;
        c->source    = RC_SRC_HOST;
        c->acquiring = false;
        c->beacons   = true;          /* nothing to tune (RP-9) */
    }
    rsp->applied = 1U;
    return RC_OK;
}

void rc_set_recording(rc_clock_t *c, int64_t t_us, bool recording)
{
    if (c == NULL)
    {
        return;
    }
    if (recording)
    {
        c->hold |= RC_HOLD_RECORDING;
        prv_update_hold(c, t_us);
        return;
    }
    c->hold &= (uint8_t)~RC_HOLD_RECORDING;
    if ((c->hold & RC_HOLD_OUT_OF_TOL) != 0U)
    {
        /* Out of tolerance during the recording: correct now. */
        c->hold &= (uint8_t)~RC_HOLD_OUT_OF_TOL;
        if (c->state == RC_ST_HOLDING)
        {
            c->state = RC_ST_LOCKED;
        }
        prv_relock(c, t_us, prv_pt_mean(c));
        return;
    }
    prv_update_hold(c, t_us);
}

void rc_tick(rc_clock_t *c, int64_t t_us)
{
    bool gps = (c != NULL) && (c->source == RC_SRC_GPS) &&
               ((c->state == RC_ST_LOCKING) || (c->state == RC_ST_LOCKED) ||
                (c->state == RC_ST_HOLDING));

    if (!gps)
    {
        return;
    }
    if (((c->hold & RC_HOLD_GPS_LOST) == 0U) &&
        ((!c->have_valid) || ((t_us - c->last_valid_t) > RC_T_GPS_US)))
    {
        c->hold     |= RC_HOLD_GPS_LOST;
        c->good_run  = 0U;
        c->grp_n     = 0U;   /* a partial group would mix before and after */
        prv_update_hold(c, t_us);
    }
}

void rc_get_info(const rc_clock_t *c, int64_t t_us, rc_info_t *out)
{
    int64_t ms;

    if ((c == NULL) || (out == NULL))
    {
        return;
    }
    (void)memset(out, 0, sizeof(*out));
    out->now_us      = rc_utc(c, t_us);
    out->clock_state = c->state;
    out->time_source = c->source;
    out->hold_flags  = c->hold;
    out->ms_since_gps = UINT32_MAX;
    if (c->have_valid)
    {
        ms = (t_us - c->last_valid_t) / RC_US_PER_MS;
        out->ms_since_gps = (ms < 0) ? 0U :
                            ((ms >= (int64_t)UINT32_MAX) ? (UINT32_MAX - 1U) :
                             (uint32_t)ms);
    }
    out->last_offset_us = prv_clamp32(c->last_offset, (int64_t)INT32_MAX);
    out->max_offset_us  = prv_clamp32(c->max_offset, (int64_t)INT32_MAX);
    out->rate_ppb       = c->rate_ppb;
    out->gps_quality    = c->last_q;
    out->gps_good_run   = c->good_run;
}

bool rc_beacons_on(const rc_clock_t *c)
{
    return (c != NULL) && c->set && c->beacons;
}

uint8_t rc_epoch(const rc_clock_t *c)
{
    return (c != NULL) ? c->epoch : 0U;
}

uint8_t rc_beacon_flags(const rc_clock_t *c)
{
    uint8_t f = 0U;

    if (c != NULL)
    {
        if (c->source == RC_SRC_GPS)
        {
            f |= RC_BF_SOURCE_GPS;
        }
        if (c->state == RC_ST_HOLDING)
        {
            f |= RC_BF_HOLDING;
        }
    }
    return f;
}
