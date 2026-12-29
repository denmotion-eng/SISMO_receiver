/**
 * @file    rclock.h
 * @brief   Receiver clock (step R6): UTC as a formula on the controller
 *          clock, tuned from GPS like a PLL (acquire, lock, track, hold),
 *          with the GPS quality gate. No Zephyr dependency; host-tested on
 *          native_sim.
 *
 * Model (docs/clocks.md 4.2):
 *     utc(t) = u0 + (t - t0) * (1 + rate_ppb / 1e9)
 * where t is the controller clock in us. The clock is never set: only u0
 * (a step) or rate_ppb (a rate change, re-based at "now" so it never jumps)
 * change. States, hold reasons and commands: docs/relay_protocol.md
 * section 7 (RP-5, RP-9 to RP-13); method and starting values:
 * docs/timesync.md section 4 (TS-2).
 *
 * The caller stamps every GPS sample on the controller clock where it
 * arrives (USB receive callback) and passes that time in; nothing here
 * reads a clock.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef RCLOCK_H
#define RCLOCK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Starting values (TS-2, RP-10, RP-13); set in R6 from measurements -- */

/*
 * The loop's tuning values can be overridden at build time (-D) to measure
 * alternatives in the host tests; the firmware uses these defaults.
 */

/** Lower envelope: the smallest offset of each group of this many. */
#define RC_ENV_N            (5U)
/** Filtered offset: mean of the last RC_PTS envelope points (about 50 s).
 *  Used by the lock check, loss of lock and leaving hold. One envelope
 *  point still scatters by hundreds of us with NAV-PVT and USB delays. */
#define RC_PTS              (10U)
/** Acquire: line fit over this much time of envelope points. */
#define RC_ACQ_US           (20000000LL)
/** Lock: filtered offset under this ... */
#ifndef RC_LOCK_ERR_US
#define RC_LOCK_ERR_US      (200LL)
#endif
/** ... and the rate estimate moved less than this over RC_LOCK_WIN_US. */
#ifndef RC_LOCK_RATE_PPB
#define RC_LOCK_RATE_PPB    (1000)
#endif
#define RC_LOCK_WIN_US      (30000000LL)
/** Loop time constants (s) and slew limits (ppb): lock, then track. */
#ifndef RC_TAU_LOCK_S
#define RC_TAU_LOCK_S       (30)
#endif
#ifndef RC_TAU_TRACK_S
#define RC_TAU_TRACK_S      (120)
#endif
#ifndef RC_SLEW_LOCK_PPB
#define RC_SLEW_LOCK_PPB    (50000)
#endif
#ifndef RC_SLEW_TRACK_PPB
#define RC_SLEW_TRACK_PPB   (5000)
#endif
/** Sanity limit of the crystal rate estimate (the crystal is +-50 ppm). */
#define RC_RATE_MAX_PPB     (200000)
/** GPS lost: no usable sample for this long (T_gps). */
#define RC_T_GPS_US         (5000000LL)
/** Loss of lock: filtered offset above E_max (RP-10). The mean of RC_PTS
 *  points replaces "N samples in a row". */
#ifndef RC_E_MAX_US
#define RC_E_MAX_US         (1000LL)
#endif
/** Good GPS samples in a row before the first step, and to end GPS lost. */
#define RC_GOOD_RUN_M       (10U)
/** Re-locking with no node recording: step instead of slew above this. */
#define RC_STEP_US          (10000LL)

/* GPS quality grades (RP-13). */
#define RC_Q_GOOD_SV        (6U)
#define RC_Q_GOOD_TACC_NS   (1000U)
#define RC_Q_USABLE_SV      (4U)
#define RC_Q_USABLE_TACC_NS (10000U)

/* ---- Protocol values (relay_protocol.md 5 and 7) ----------------------- */

/** R_SET_TIME mode. */
#define RC_MODE_STEP_GPS    (0U)
#define RC_MODE_GPS_SAMPLE  (1U)
#define RC_MODE_HOST        (2U)

/** clock_state. */
#define RC_ST_NOT_SET       (0U)
#define RC_ST_LOCKING       (1U)
#define RC_ST_LOCKED        (2U)
#define RC_ST_HOLDING       (3U)
#define RC_ST_FREE          (4U)

/** time_source. */
#define RC_SRC_NONE         (0U)
#define RC_SRC_GPS          (1U)
#define RC_SRC_HOST         (2U)

/** hold_flags. */
#define RC_HOLD_RECORDING   (0x01U)
#define RC_HOLD_GPS_LOST    (0x02U)
#define RC_HOLD_OUT_OF_TOL  (0x04U)

/** gps_flags in R_SET_TIME: all five needed for grade 1 or 2. */
#define RC_GF_VALID_DATE    (0x01U)
#define RC_GF_VALID_TIME    (0x02U)
#define RC_GF_FULLY_RESOLVED (0x04U)
#define RC_GF_FIX_OK        (0x08U)
#define RC_GF_VALID_UTC     (0x10U)
#define RC_GF_ALL           (0x1FU)

/** NAV-PVT fixType values accepted (3D, GNSS + dead reckoning). */
#define RC_FIX_3D           (3U)
#define RC_FIX_GNSS_DR      (4U)

/** gps_quality. */
#define RC_Q_NOT_USABLE     (0U)
#define RC_Q_USABLE         (1U)
#define RC_Q_GOOD           (2U)

/** SYNC_BEACON flags (timesync.md 6): bits 0 and 1. */
#define RC_BF_SOURCE_GPS    (0x01U)
#define RC_BF_HOLDING       (0x02U)

/** Result of rc_set_time(); the relay maps it to a status code. */
typedef enum
{
    RC_OK = 0,
    RC_E_PARAM,          /**< Unknown mode: BAD_PARAM                    */
    RC_E_RECORDING,      /**< Mode 0 or 2 while a node records: RECORDING */
    RC_E_GPS_NOT_READY   /**< Mode 0 before M good samples: GPS_NOT_READY */
} rc_result_t;

/** The quality fields of an R_SET_TIME (modes 0 and 1). */
typedef struct
{
    uint8_t  fix_type;
    uint8_t  num_sv;
    uint8_t  gps_flags;
    uint32_t t_acc_ns;
} rc_gps_q_t;

/** R_SET_TIME response fields. */
typedef struct
{
    int32_t offset_us;   /**< Receiver clock minus utc_us, before any change */
    uint8_t applied;
    uint8_t gps_quality;
} rc_set_rsp_t;

/** R_GET_TIME response fields (relay_protocol.md 5). */
typedef struct
{
    int64_t  now_us;
    uint8_t  clock_state;
    uint8_t  time_source;
    uint8_t  hold_flags;
    uint32_t ms_since_gps;
    int32_t  last_offset_us;
    int32_t  max_offset_us;
    int32_t  rate_ppb;
    uint8_t  gps_quality;
    uint8_t  gps_good_run;
} rc_info_t;

/** Lower-envelope points kept for the acquire fit (20 s / 5 s = 4, room for
 *  late groups). */
#define RC_ACQ_PTS_MAX      (16U)

/** Clock state. Opaque: use the functions below. */
typedef struct
{
    /* Model. */
    bool     set;
    int64_t  u0_us;
    int64_t  t0_us;
    int32_t  rate_ppb;       /* applied now: freq + phase term          */
    int32_t  freq_ppb;       /* crystal estimate (loop integrator)      */

    uint8_t  state;
    uint8_t  source;
    uint8_t  hold;
    bool     acquiring;      /* sub-phase of RC_ST_LOCKING              */
    bool     beacons;        /* beacons running (after the first lock)  */
    uint8_t  epoch;

    /* GPS bookkeeping. */
    bool     have_valid;
    int64_t  last_valid_t;
    uint8_t  last_q;
    uint8_t  good_run;
    int64_t  last_offset;
    int64_t  max_offset;     /* signed, largest magnitude since hold/free */

    /* Lower envelope group. */
    uint32_t grp_n;
    int64_t  grp_min;
    int64_t  grp_t;

    /* Filtered offset: ring of the last RC_PTS envelope points. */
    int64_t  pt_e[RC_PTS];
    uint32_t pt_n;
    uint32_t pt_next;

    /* Acquire points. */
    uint32_t acq_n;
    int64_t  acq_t0;
    int64_t  acq_t[RC_ACQ_PTS_MAX];
    int64_t  acq_off[RC_ACQ_PTS_MAX];

    /* Lock and track loop. */
    bool     have_pt;
    int64_t  last_pt_t;
    int64_t  ref_t;
    int32_t  ref_freq;
    int32_t  last_move_ppb;
    bool     have_move;
} rc_clock_t;

/** Start not set: no time, no beacons. */
void rc_init(rc_clock_t *c);

/** Receiver UTC (us since 1970) at controller time t_us; 0 if not set. */
int64_t rc_utc(const rc_clock_t *c, int64_t t_us);

/** Grade the quality fields of a GPS sample (RP-13). */
uint8_t rc_grade(const rc_gps_q_t *q);

/**
 * Handle R_SET_TIME. t_arr_us is the controller time when the frame
 * arrived, utc_us the host's time for that moment.
 * @return RC_OK, or why it was refused (nothing changed, but a GPS sample
 *         of a refused mode 0 is still graded and counted).
 */
rc_result_t rc_set_time(rc_clock_t *c, int64_t t_arr_us, int64_t utc_us,
                        uint8_t mode, const rc_gps_q_t *q, rc_set_rsp_t *rsp);

/** A node started or stopped recording (hold reason bit 0). */
void rc_set_recording(rc_clock_t *c, int64_t t_us, bool recording);

/** Periodic check (about once a second): GPS lost after RC_T_GPS_US. */
void rc_tick(rc_clock_t *c, int64_t t_us);

/** R_GET_TIME fields at controller time t_us. */
void rc_get_info(const rc_clock_t *c, int64_t t_us, rc_info_t *out);

/** True while beacons are to be sent (after the first lock, or host clock). */
bool rc_beacons_on(const rc_clock_t *c);

/** SYNC_BEACON epoch: incremented at each step once beacons have started. */
uint8_t rc_epoch(const rc_clock_t *c);

/** SYNC_BEACON flags bits 0-1. */
uint8_t rc_beacon_flags(const rc_clock_t *c);

#ifdef __cplusplus
}
#endif

#endif /* RCLOCK_H */
