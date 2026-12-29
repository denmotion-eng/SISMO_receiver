/**
 * @file    test_rclock.c
 * @brief   Receiver clock (rclock.c), checked against docs/relay_protocol.md
 *          section 7 (RP-5, RP-9 to RP-13) and docs/timesync.md section 4.
 *
 * Simulation: true time T (us). The receiver crystal runs SIM_PPM fast with
 * an arbitrary start offset. A GPS sample is taken every second at T_k; it
 * reaches the receiver after a delay d_k (NAV-PVT latency plus USB) of
 * 0.3-3 ms, with a 40 ms late sample now and then. The host sends
 * utc_us = UTC of T_k (it cannot know d_k), so the measured offset is d_k
 * plus the receiver's own error: the lower envelope follows the smallest
 * delays.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "rclock.h"

#define SIM_UTC0     (1798000000000000LL)   /* about 2026-12-23, in us */
#define SIM_T_OFS    (123456789LL)          /* controller time at T = 0 */
#define SIM_PPM      (20LL)                 /* crystal 20 ppm fast      */
#define SIM_D_MIN    (300LL)
#define SIM_D_SPAN   (2700LL)
#define SIM_SPIKE_US (40000LL)
#define US           (1000000LL)

typedef struct
{
    rc_clock_t c;
    int64_t    T;          /* true time of the next GPS epoch, us */
    uint32_t   rng;
    int64_t    gps_err;    /* GPS jump added to utc_us             */
    rc_gps_q_t q;
} sim_t;

static const rc_gps_q_t s_good   = { RC_FIX_3D, 9U, RC_GF_ALL, 30U };
static const rc_gps_q_t s_usable = { RC_FIX_3D, 5U, RC_GF_ALL, 5000U };
static const rc_gps_q_t s_bad    = { RC_FIX_3D, 3U, RC_GF_ALL, 30U };

static int64_t sim_ctrl(int64_t T)
{
    return SIM_T_OFS + T + ((T * SIM_PPM) / 1000000LL);
}

static uint32_t sim_rand(sim_t *s)
{
    s->rng = (s->rng * 1103515245U) + 12345U;
    return s->rng >> 8;
}

static void sim_init(sim_t *s)
{
    (void)memset(s, 0, sizeof(*s));
    rc_init(&s->c);
    s->T   = 1000LL * US;
    s->rng = 1U;
    s->q   = s_good;
}

/* One GPS second: a sample in the given mode, then the 1 s tick. */
static rc_result_t sim_step(sim_t *s, uint8_t mode, rc_set_rsp_t *rsp)
{
    uint32_t    k = (uint32_t)(s->T / US);
    int64_t     d = SIM_D_MIN + (int64_t)(sim_rand(s) % (uint32_t)SIM_D_SPAN);
    rc_result_t r;

    if ((k % 37U) == 0U)
    {
        d += SIM_SPIKE_US;
    }
    r = rc_set_time(&s->c, sim_ctrl(s->T + d), SIM_UTC0 + s->T + s->gps_err,
                    mode, &s->q, rsp);
    rc_tick(&s->c, sim_ctrl(s->T + 500000LL));
    s->T += US;
    return r;
}

/* Receiver UTC minus true UTC, now. */
static int64_t sim_err(const sim_t *s)
{
    return rc_utc(&s->c, sim_ctrl(s->T)) - (SIM_UTC0 + s->T);
}

/* GPS samples until locked, no step. @return seconds taken, or -1. */
static int32_t sim_until_locked(sim_t *s, int32_t limit_s)
{
    rc_info_t info;
    int32_t   i;

    for (i = 0; i < limit_s; i++)
    {
        rc_get_info(&s->c, sim_ctrl(s->T), &info);
        if (info.clock_state == RC_ST_LOCKED)
        {
            return i;
        }
        (void)sim_step(s, RC_MODE_GPS_SAMPLE, NULL);
    }
    return -1;
}

/* M good samples, the first step, then samples until locked (or limit). */
static int32_t sim_lock(sim_t *s, int32_t limit_s)
{
    rc_info_t info;
    int32_t   i;

    for (i = 0; i < (int32_t)RC_GOOD_RUN_M; i++)
    {
        (void)sim_step(s, RC_MODE_GPS_SAMPLE, NULL);
    }
    zassert_equal(sim_step(s, RC_MODE_STEP_GPS, NULL), RC_OK, "first step");
    for (i = 0; i < limit_s; i++)
    {
        rc_get_info(&s->c, sim_ctrl(s->T), &info);
        if (info.clock_state == RC_ST_LOCKED)
        {
            return i;
        }
        (void)sim_step(s, RC_MODE_GPS_SAMPLE, NULL);
    }
    return -1;
}

static void sim_run(sim_t *s, int32_t seconds)
{
    int32_t i;

    for (i = 0; i < seconds; i++)
    {
        (void)sim_step(s, RC_MODE_GPS_SAMPLE, NULL);
    }
}

static uint8_t sim_state(const sim_t *s)
{
    rc_info_t info;

    rc_get_info(&s->c, sim_ctrl(s->T), &info);
    return info.clock_state;
}

/* ---- Quality gate (RP-13) ---------------------------------------------- */

ZTEST_SUITE(rclock_gate, NULL, NULL, NULL, NULL, NULL);

ZTEST(rclock_gate, test_grades)
{
    rc_gps_q_t q = s_good;

    zassert_equal(rc_grade(&q), RC_Q_GOOD, "good");
    q.num_sv = 6U;  q.t_acc_ns = 1000U;
    zassert_equal(rc_grade(&q), RC_Q_GOOD, "good at the limits");
    q.num_sv = 5U;
    zassert_equal(rc_grade(&q), RC_Q_USABLE, "5 satellites: usable");
    q.num_sv = 9U;  q.t_acc_ns = 1001U;
    zassert_equal(rc_grade(&q), RC_Q_USABLE, "tAcc over 1 us: usable");
    q.t_acc_ns = 10001U;
    zassert_equal(rc_grade(&q), RC_Q_NOT_USABLE, "tAcc over 10 us");
    q = s_good;  q.num_sv = 3U;
    zassert_equal(rc_grade(&q), RC_Q_NOT_USABLE, "3 satellites");
    q = s_good;  q.gps_flags = RC_GF_ALL & (uint8_t)~RC_GF_VALID_UTC;
    zassert_equal(rc_grade(&q), RC_Q_NOT_USABLE, "leap seconds unknown");
    q = s_good;  q.fix_type = 2U;
    zassert_equal(rc_grade(&q), RC_Q_NOT_USABLE, "2D fix");
    q.fix_type = RC_FIX_GNSS_DR;
    zassert_equal(rc_grade(&q), RC_Q_GOOD, "GNSS + dead reckoning");
    q.fix_type = 5U;
    zassert_equal(rc_grade(&q), RC_Q_NOT_USABLE, "time only fix");
}

ZTEST(rclock_gate, test_first_step_needs_m_good)
{
    sim_t        s;
    rc_set_rsp_t rsp;
    rc_info_t    info;
    int32_t      i;

    sim_init(&s);
    (void)sim_step(&s, RC_MODE_GPS_SAMPLE, &rsp);
    zassert_equal(rsp.applied, 0U, "not set: counted only");
    zassert_equal(rsp.offset_us, 0, "not set: no offset");
    zassert_equal(rc_utc(&s.c, sim_ctrl(s.T)), 0, "no time yet");
    zassert_false(rc_beacons_on(&s.c), "no beacons");

    for (i = 1; i < (int32_t)RC_GOOD_RUN_M - 1; i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
    }
    /* M - 1 good so far: this one is good, but not M before it. */
    zassert_equal(sim_step(&s, RC_MODE_STEP_GPS, &rsp), RC_E_GPS_NOT_READY,
                  "too early");
    zassert_equal(rsp.gps_quality, RC_Q_GOOD, "graded anyway");
    /* Now M good before it. */
    zassert_equal(sim_step(&s, RC_MODE_STEP_GPS, &rsp), RC_OK, "step");
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_equal(info.clock_state, RC_ST_LOCKING, "locking");
    zassert_equal(info.time_source, RC_SRC_GPS, "GPS");
    zassert_false(rc_beacons_on(&s.c), "no beacons until locked");
}

ZTEST(rclock_gate, test_bad_sample_resets_run)
{
    sim_t s;
    int32_t i;

    sim_init(&s);
    for (i = 0; i < (int32_t)RC_GOOD_RUN_M; i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
    }
    s.q = s_usable;
    (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
    s.q = s_good;
    zassert_equal(sim_step(&s, RC_MODE_STEP_GPS, NULL), RC_E_GPS_NOT_READY,
                  "a usable sample breaks the good run");
}

/* ---- Model ------------------------------------------------------------- */

ZTEST_SUITE(rclock_model, NULL, NULL, NULL, NULL, NULL);

ZTEST(rclock_model, test_host_clock_free_running)
{
    rc_clock_t   c;
    rc_set_rsp_t rsp;
    rc_info_t    info;

    rc_init(&c);
    zassert_equal(rc_set_time(&c, 5000LL, SIM_UTC0, RC_MODE_HOST, NULL, &rsp),
                  RC_OK, "mode 2");
    zassert_equal(rc_utc(&c, 5000LL), SIM_UTC0, "set");
    /* 10 h later, exactly 10 h on: rate 0, no overflow in the arithmetic. */
    zassert_equal(rc_utc(&c, 5000LL + (36000LL * US)),
                  SIM_UTC0 + (36000LL * US), "10 h");
    zassert_true(rc_beacons_on(&c), "beacons at once (RP-9)");
    zassert_equal(rc_beacon_flags(&c), 0U, "host clock, not holding");

    /* GPS samples are measured, never applied. */
    zassert_equal(rc_set_time(&c, 5000LL + US, SIM_UTC0 + US - 700LL,
                              RC_MODE_GPS_SAMPLE, &s_good, &rsp), RC_OK, "s");
    zassert_equal(rsp.applied, 0U, "not applied");
    zassert_equal(rsp.offset_us, 700, "offset measured");
    rc_get_info(&c, 5000LL + US, &info);
    zassert_equal(info.clock_state, RC_ST_FREE, "still free-running");
    zassert_equal(info.max_offset_us, 700, "max offset kept");

    /* No step while a node records. */
    rc_set_recording(&c, 5000LL + US, true);
    zassert_equal(rc_set_time(&c, 5000LL + US, SIM_UTC0, RC_MODE_HOST, NULL,
                              &rsp), RC_E_RECORDING, "recording");
    zassert_equal(rc_set_time(&c, 5000LL + US, SIM_UTC0, 3U, NULL, &rsp),
                  RC_E_PARAM, "unknown mode");
}

/* relay_protocol.md 5: before any node follows the clock, a node recording
 * (grab mode, started unsynced) does not stop the setting. */
ZTEST(rclock_model, test_set_while_recording_before_beacons)
{
    static rc_clock_t c;
    rc_set_rsp_t      rsp;
    int64_t           t = 1000000LL;
    uint32_t          i;

    rc_init(&c);
    rc_set_recording(&c, t, true);
    zassert_equal(rc_set_time(&c, t, SIM_UTC0, RC_MODE_HOST, NULL, &rsp),
                  RC_OK, "mode 2 while not set");
    zassert_equal(rc_set_time(&c, t, SIM_UTC0, RC_MODE_HOST, NULL, &rsp),
                  RC_E_RECORDING, "mode 2 again: set, refused");
    zassert_equal(rc_set_time(&c, t, SIM_UTC0, RC_MODE_STEP_GPS, &s_good,
                              &rsp), RC_E_RECORDING,
                  "mode 0 with beacons running (host clock)");

    rc_init(&c);
    rc_set_recording(&c, t, true);
    for (i = 0U; i <= RC_GOOD_RUN_M; i++)
    {
        t += 1000000LL;
        (void)rc_set_time(&c, t, SIM_UTC0 + t, RC_MODE_GPS_SAMPLE, &s_good,
                          &rsp);
    }
    t += 1000000LL;
    zassert_equal(rc_set_time(&c, t, SIM_UTC0 + t, RC_MODE_STEP_GPS,
                              &s_good, &rsp), RC_OK,
                  "mode 0 before beacons start");
    zassert_false(rc_beacons_on(&c), "beacons wait for the lock");
    t += 1000000LL;
    zassert_equal(rc_set_time(&c, t, SIM_UTC0 + t, RC_MODE_STEP_GPS,
                              &s_good, &rsp), RC_OK,
                  "mode 0 again while locking: still no beacons, allowed");
}

/* ---- Loop with simulated GPS ------------------------------------------- */

ZTEST_SUITE(rclock_loop, NULL, NULL, NULL, NULL, NULL);

ZTEST(rclock_loop, test_locks_and_tracks)
{
    static sim_t s;
    rc_info_t    info;
    int64_t      err;
    int64_t      prev;
    int64_t      now;
    int64_t      worst = 0;
    int64_t      dev_early = 0;
    int64_t      dev_late = 0;
    int64_t      err_1200 = 0;
    int32_t      t_lock;
    int32_t      i;

    sim_init(&s);
    t_lock = sim_lock(&s, 600);
    zassert_true(t_lock > 0, "locked within 600 s");
    TC_PRINT("locked %d s after the first step\n", t_lock);
    zassert_true(rc_beacons_on(&s.c), "beacons after the first lock");
    zassert_equal(rc_beacon_flags(&s.c), RC_BF_SOURCE_GPS, "GPS");

    /* Track for 30 min: no jump, small error, crystal rate found. A second
     * of true time must read 1 s on the clock to within its rate error:
     * the slew cap (5 ppm in track) plus the integrator's noise. The first
     * 120 s still carry the lock phase's larger corrections. */
    prev = rc_utc(&s.c, sim_ctrl(s.T));
    for (i = 0; i < 1800; i++)
    {
        int64_t dev;

        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
        now = rc_utc(&s.c, sim_ctrl(s.T));
        dev = now - prev - US;
        dev = (dev < 0) ? -dev : dev;
        if (i < 120)
        {
            dev_early = (dev > dev_early) ? dev : dev_early;
        }
        else
        {
            dev_late = (dev > dev_late) ? dev : dev_late;
        }
        prev = now;
        err  = sim_err(&s);
        if (i == 1199)
        {
            err_1200 = err;
        }
        if ((err > worst) || (-err > worst))
        {
            worst = (err < 0) ? -err : err;
        }
    }
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    TC_PRINT("tracking: error %lld us, worst %lld us, rate %d ppb\n",
             (long long)sim_err(&s), (long long)worst, info.rate_ppb);
    TC_PRINT("rate off true, us per s: first 120 s %lld, then %lld\n",
             (long long)dev_early, (long long)dev_late);
    zassert_true(dev_late <= 8LL, "track: within 8 ppm (%lld)",
                 (long long)dev_late);
    zassert_equal(info.clock_state, RC_ST_LOCKED, "still locked");
    /* Average rate over the last 10 min: the crystal (20 ppm fast) is
     * corrected to within 1 ppm, so the error moved under 600 us. The
     * instant rate also carries the loop's proportional term. */
    TC_PRINT("error moved %lld us over the last 600 s\n",
             (long long)(sim_err(&s) - err_1200));
    zassert_within(sim_err(&s) - err_1200, 0LL, 600LL, "average rate");
    /* It follows the smallest delays (0.3 ms and up): the receiver sits
     * that much behind true UTC, plus the loop's noise. */
    zassert_true(worst < 1500LL, "worst %lld us", (long long)worst);
}

ZTEST(rclock_loop, test_hold_while_recording)
{
    static sim_t s;
    rc_info_t    info;
    rc_set_rsp_t rsp;
    int32_t      rate;

    sim_init(&s);
    zassert_true(sim_lock(&s, 600) > 0, "locked");
    sim_run(&s, 300);
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    rate = info.rate_ppb;

    rc_set_recording(&s.c, sim_ctrl(s.T), true);
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_equal(info.clock_state, RC_ST_HOLDING, "holding");
    zassert_equal(info.hold_flags, RC_HOLD_RECORDING, "bit 0");
    zassert_true(rc_beacons_on(&s.c), "beacons go on");
    zassert_equal(rc_beacon_flags(&s.c), RC_BF_SOURCE_GPS | RC_BF_HOLDING,
                  "flags");

    (void)sim_step(&s, RC_MODE_GPS_SAMPLE, &rsp);
    zassert_equal(rsp.applied, 0U, "measured only");
    sim_run(&s, 120);
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_within(info.rate_ppb, rate, 5000, "rate frozen near the crystal");
    zassert_true(info.max_offset_us != 0, "offset kept for the log");
    zassert_equal(sim_step(&s, RC_MODE_STEP_GPS, NULL), RC_E_RECORDING,
                  "no step while recording");

    rc_set_recording(&s.c, sim_ctrl(s.T), false);
    zassert_equal(sim_state(&s), RC_ST_LOCKED, "locked again");
    (void)sim_step(&s, RC_MODE_GPS_SAMPLE, &rsp);
    zassert_equal(rsp.applied, 1U, "applied again");
}

ZTEST(rclock_loop, test_gps_lost_and_back)
{
    static sim_t s;
    rc_info_t    info;
    int32_t      i;

    sim_init(&s);
    zassert_true(sim_lock(&s, 600) > 0, "locked");
    sim_run(&s, 60);

    /* 6 s with no sample at all. */
    for (i = 0; i < 6; i++)
    {
        s.T += US;
        rc_tick(&s.c, sim_ctrl(s.T));
    }
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_equal(info.clock_state, RC_ST_HOLDING, "holding");
    zassert_equal(info.hold_flags, RC_HOLD_GPS_LOST, "bit 1");
    zassert_true(info.ms_since_gps > 5000U, "ms_since_gps %u",
                 info.ms_since_gps);

    /* Back: M - 1 good samples are not enough. */
    sim_run(&s, (int32_t)RC_GOOD_RUN_M - 1);
    zassert_equal(sim_state(&s), RC_ST_HOLDING, "still holding");
    sim_run(&s, 1);
    zassert_equal(sim_state(&s), RC_ST_LOCKED, "locked after M good");
}

ZTEST(rclock_loop, test_not_usable_counts_as_lost)
{
    static sim_t s;
    rc_set_rsp_t rsp;
    rc_info_t    info;
    int32_t      i;

    sim_init(&s);
    zassert_true(sim_lock(&s, 600) > 0, "locked");
    s.q = s_bad;
    for (i = 0; i < 7; i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, &rsp);
        zassert_equal(rsp.applied, 0U, "never applied");
        zassert_equal(rsp.gps_quality, RC_Q_NOT_USABLE, "graded 0");
    }
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_equal(info.hold_flags, RC_HOLD_GPS_LOST, "GPS lost");

    /* Usable (not good) samples do not end GPS lost. */
    s.q = s_usable;
    sim_run(&s, 20);
    zassert_equal(sim_state(&s), RC_ST_HOLDING, "usable is not enough");
    s.q = s_good;
    sim_run(&s, (int32_t)RC_GOOD_RUN_M);
    zassert_equal(sim_state(&s), RC_ST_LOCKED, "good again");
}

ZTEST(rclock_loop, test_gps_jump_relocks)
{
    static sim_t s;
    uint8_t      epoch;
    int32_t      i;
    bool         relocked = false;

    sim_init(&s);
    zassert_true(sim_lock(&s, 600) > 0, "locked");
    sim_run(&s, 60);
    epoch = rc_epoch(&s.c);

    /* GPS jumps 3 ms (receiver now 3 ms ahead): out of tolerance, no node
     * recording: re-locks by slew (under RC_STEP_US), same epoch. */
    s.gps_err = -3000LL;
    for (i = 0; (i < 20) && !relocked; i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
        relocked = (sim_state(&s) == RC_ST_LOCKING);
    }
    zassert_true(relocked, "re-locking after a 3 ms jump");
    zassert_equal(rc_epoch(&s.c), epoch, "slew: no new epoch");
    zassert_true(rc_beacons_on(&s.c), "beacons go on");

    /* A 50 ms jump: step, new epoch. */
    sim_init(&s);
    zassert_true(sim_lock(&s, 600) > 0, "locked");
    sim_run(&s, 60);
    epoch = rc_epoch(&s.c);
    s.gps_err = -50000LL;
    for (i = 0; i < 20; i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
    }
    zassert_equal(rc_epoch(&s.c), (uint8_t)(epoch + 1U), "step: new epoch");
    zassert_false(rc_beacons_on(&s.c), "step: no beacons until locked");
    zassert_true(sim_until_locked(&s, 600) >= 0, "locked again");
    zassert_true(rc_beacons_on(&s.c), "beacons back at the lock");
}

/* A node records (started unsynced) before the clock locks: the step and
 * the lock go on, and at the lock the clock holds at once (bit 0 kept). */
ZTEST(rclock_loop, test_locks_into_hold_while_recording)
{
    static sim_t s;
    rc_info_t    info;
    int32_t      i;

    sim_init(&s);
    rc_set_recording(&s.c, sim_ctrl(s.T), true);
    for (i = 0; i < (int32_t)RC_GOOD_RUN_M; i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
    }
    zassert_equal(sim_step(&s, RC_MODE_STEP_GPS, NULL), RC_OK,
                  "step before beacons, a node recording");
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_equal(info.hold_flags, RC_HOLD_RECORDING, "bit 0 kept");
    for (i = 0; (i < 600) && (sim_state(&s) == RC_ST_LOCKING); i++)
    {
        (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
    }
    zassert_equal(sim_state(&s), RC_ST_HOLDING, "locks straight into hold");
    zassert_true(rc_beacons_on(&s.c), "beacons on");
    rc_set_recording(&s.c, sim_ctrl(s.T), false);
    zassert_equal(sim_state(&s), RC_ST_LOCKED, "recording ends: locked");
}

ZTEST(rclock_loop, test_out_of_tolerance_while_recording)
{
    static sim_t s;
    rc_info_t    info;
    uint8_t      epoch;

    sim_init(&s);
    zassert_true(sim_lock(&s, 600) > 0, "locked");
    sim_run(&s, 60);
    rc_set_recording(&s.c, sim_ctrl(s.T), true);
    epoch = rc_epoch(&s.c);
    s.gps_err = -50000LL;
    sim_run(&s, 20);
    rc_get_info(&s.c, sim_ctrl(s.T), &info);
    zassert_equal(info.clock_state, RC_ST_HOLDING, "holding");
    zassert_equal(info.hold_flags, RC_HOLD_RECORDING | RC_HOLD_OUT_OF_TOL,
                  "flag only while recording");
    zassert_equal(rc_epoch(&s.c), epoch, "nothing stepped");

    rc_set_recording(&s.c, sim_ctrl(s.T), false);
    zassert_equal(sim_state(&s), RC_ST_LOCKING, "corrects after");
    zassert_equal(rc_epoch(&s.c), (uint8_t)(epoch + 1U), "stepped: epoch");
    zassert_false(rc_beacons_on(&s.c), "stepped: no beacons until locked");
    zassert_true(sim_until_locked(&s, 600) >= 0, "locked again");
    zassert_true(rc_beacons_on(&s.c), "beacons back at the lock");
}

/* Measurement, not a check: 3 seeds, 1 h each, printed for tuning (build
 * with -DRC_TAU_LOCK_S=... etc. to compare values; see rclock.h). */
ZTEST(rclock_loop, test_zz_measure)
{
    static sim_t s;
    rc_info_t    info;
    uint32_t     seed;

    for (seed = 1U; seed <= 3U; seed++)
    {
        int64_t prev;
        int64_t now;
        int64_t dev;
        int64_t dev_max = 0;
        int64_t err;
        int64_t err_max = 0;
        int64_t err_sum = 0;
        int32_t n = 0;
        int32_t relocks = 0;
        int32_t t_lock;
        int32_t i;
        uint8_t st_prev = RC_ST_LOCKED;

        sim_init(&s);
        s.rng = seed * 7919U;
        t_lock = sim_lock(&s, 1800);
        prev = rc_utc(&s.c, sim_ctrl(s.T));
        for (i = 0; i < 3600; i++)
        {
            (void)sim_step(&s, RC_MODE_GPS_SAMPLE, NULL);
            rc_get_info(&s.c, sim_ctrl(s.T), &info);
            if ((info.clock_state == RC_ST_LOCKING) && (st_prev != RC_ST_LOCKING))
            {
                relocks++;
            }
            st_prev = info.clock_state;
            now = rc_utc(&s.c, sim_ctrl(s.T));
            dev = now - prev - US;
            dev = (dev < 0) ? -dev : dev;
            if ((i >= 120) && (dev > dev_max))
            {
                dev_max = dev;
            }
            prev = now;
            err = sim_err(&s);
            err_sum += err;
            n++;
            err = (err < 0) ? -err : err;
            err_max = (err > err_max) ? err : err_max;
        }
        TC_PRINT("MEAS tau %d/%d E_max %lld seed %u: lock %d s, relocks %d, "
                 "rate wobble %lld ppm, err mean %lld max %lld us, rate %d\n",
                 RC_TAU_LOCK_S, RC_TAU_TRACK_S, (long long)RC_E_MAX_US, seed,
                 t_lock, relocks, (long long)dev_max,
                 (long long)(err_sum / n), (long long)err_max, info.rate_ppb);
    }
}
