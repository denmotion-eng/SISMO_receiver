# SISMO clocks — how every timestamp is made (current timing spec)

**Status (2026-12-26):** explanation for Denis. It describes the whole chain from accelerometer
sample to backend, with the sync method proposed in `timesync.md` (option D, stamp the connection
event; proposal TS-1, not decided). Every part is marked **built** (it runs in the firmware or
SISMO_web today) or **proposed** (R6 and node step 9). The numbers come from bench measurements
unless marked "expected".

Changes since 2026-12-24 (all built, in SISMO_node and SISMO_web; nothing changed in the receiver):
- One clock for every node time: `GET_TIME` and session start times now read the sample clock
  (TIMER2), not the uptime clock (SISMO_node `abb8106`, §3).
- Time-step check on each FIFO drain (SISMO_node `34b4a7d`, `81c4417`) and the stale INT1 edges
  (log_format.md 3.3, `784a262`), §2.
- SISMO_web talks to the nodes straight over the PC's Bluetooth (`--source ble`, no receiver),
  puts live data on UTC from arrival times, and puts flash data on UTC from `GET_TIME` reads at
  the start and stop of a recording (§8). That is the timing in use until R6.

Changes on 2026-12-28 (documentation; decisions by Denis, node changes still to propose in
SISMO_node):
- §3: how `t0_us` is computed from the INT1 edge, and what `timebase_from_local()` does.
- §6 and §10: a session keeps the time base it started on; an unsynced start needs
  `allow_unsynced` (user confirmation); beacons measured only during an unsynced session;
  `SYNC_DEGRADED` after the holdover limit in a synced session, kept to the end of the session; a new receiver clock (new `boot_id` in the beacon) ignored while recording.
- §4.3: GPS quality gate before the receiver's PLL (RP-13).

Contents:
1. All the clocks at a glance
2. The ADXL313 and the INT1 timestamp (node, built)
3. From local time to block and preview times (node, built)
4. GPS time to the receiver clock (proposed)
5. The BLE clocks and where each side stamps (proposed, option D)
6. The node's synced clock (proposed)
7. Preview and raw data: what differs
8. Correction and recovery in the backend and the PC tool
9. Error budget
10. Without a clock, and when things fail

---

## 1. All the clocks at a glance

Eight oscillators take part. Each arrow is a place where one clock is measured against another.

```
                      ZUBoard                          Receiver (XIAO nRF52840)
 GPS satellites   ┌──────────────────┐   USB    ┌─────────────────────────────────────┐
   (UTC, atomic)  │ Linux clock      │ ───────► │ LFXO 32.768 kHz (±50 ppm setting)   │
        │         │ (backend)        │ R_SET_   │  ├─ RTC0: BLE controller clock (µs) │
        ▼         └──────────────────┘ TIME     │  └─ RTC1: Zephyr system clock       │
 ┌──────────────┐   UART, NAV-PVT 10 Hz         │ HFXO 32 MHz: radio, USB             │
 │ u-blox       │ ─────────────────────►        │                                     │
 │ MIA-M10Q     │  ZUBoard                      │ "Receiver UTC" = model on RTC0 (§4) │
 └──────────────┘                               └──────────────────┬──────────────────┘
                                                                   │ BLE: connection
                                                                   │ events, anchor
                                                                   ▼ points (§5)
                      Node (nRF5340), × 4
 ┌─────────────────────────────────────────────────────────────────────────────────────┐
 │ Network core: LFXO 32.768 kHz ── RTC0: BLE controller clock (µs)                    │
 │ App core:     same LFXO ──────── RTC0 mirror (started with the network core's)     │
 │               HFXO 32 MHz ────── TIMER2 at 1 MHz: "node local time" (µs since boot) │
 │ ADXL313:      its own internal oscillator, ≈3296 Hz at the 3200 Hz setting (+3 %)   │
 └─────────────────────────────────────────────────────────────────────────────────────┘

 Bench path today (no receiver): PC Bluetooth ──BLE──► nodes; SISMO_web stamps arrivals on the
 PC clock and reads GET_TIME at the start and stop of a recording (§8.3, §8.4).
```

| Clock | Where | What it times | Accuracy |
| --- | --- | --- | --- |
| GPS (UTC) | Satellites, through the u-blox module | Absolute time | ns at the module; the path to the ZUBoard adds delay (§4) |
| ZUBoard Linux clock | Backend | Arrival times of GPS messages | Not trusted for UTC (rule RP-5) |
| Receiver LFXO | XIAO | BLE controller clock, the receiver's UTC model | ±50 ppm raw; corrected from GPS (§4) |
| Node LFXO | Each node | Node BLE controller clock; Zephyr uptime (used only to extend TIMER2 past its wrap, §3) | ±20–50 ppm; follows the receiver (§6) |
| Node HFXO | Each node | TIMER2: every node time the central sees (samples, preview, `GET_TIME`, session start) | Within 14 ppm of the node LFXO on the DK; 15 ppm on SISMO-1 (2.0 s after 38 h) |
| ADXL313 oscillator | Each sensor | When samples are taken | +3.0 to +3.1 % fast, wanders 50–110 ppm in a session (measured) |

The design idea in one line: **the ADXL313 decides when samples are taken, TIMER2 measures when
that happened, BLE anchor points carry the receiver's time to TIMER2's time base, and GPS keeps
the receiver near true UTC.**

---

## 2. The ADXL313 and the INT1 timestamp (node, built)

The ADXL313 samples on its own oscillator, not the nRF clock. Its rate is about 3 % off the
nominal value and differs per sensor. So the node does not use a "sample number × period" time:
it **measures** when samples come out, with hardware.

```
ADXL313 output (≈3296 Hz, own oscillator; period ≈ 303.4 µs)
 │ s0 │ s1 │ s2 │ ... │ s15 │ s16 │ s17 │ ... │ s31 │ s32 │ ...
                          ▲                       ▲
       FIFO reaches 16 ───┘ INT1 rises            └─ next INT1 (16 samples later, ≈4.85 ms)

INT1 pin ─► GPIOTE IN event ─► DPPI channel ─► TIMER2 TASKS_CAPTURE[0]
            (hardware path, no CPU, no interrupt latency: < 1 µs)
TIMER2 = 1 MHz from HFXO, 32 bits (wraps every 71.6 min; edges are chained, so the wrap never shows)
```

Then, in software (the sampling thread, later and at its own pace):

```
t_edge   = TIMER2 value latched at the edge (exact)
period   = measured: µs between edges ÷ samples counted between them (the real rate)
t_first  = t_edge − 15 × period      ← the FIFO holds 16 samples at the edge; the newest is at t_edge
```

- **Why the capture is exact:** the CPU only reads the latched value. When the thread runs does not
  matter.
- **Measured rate:** samples ÷ time between edges over several seconds, about 0.05 ppm over 20 s.
  The node prints it (`RATE` line) and sends it in each preview frame (`rate_mhz`, RD-5).
- **Overrun** (the thread was too late, the FIFO filled to 32): the node counts the lost samples and
  times the 32 it has from "now".
- **Missed edge:** a poll after 50 ms continues from the previous drain.
- The first edge after start-up is discarded: the FIFO may already have been full.

**Check of each drain (built, 2026-12-26).** The node also predicts the edge time by counting the
samples read since the previous drain, and compares:

```
diff = t_edge(measured) − t_edge(predicted from the sample count)

  diff > +1.5 periods (+0.5 after an overrun) ─► samples lost: counted, GAP, sample_index jumps
  diff < −0.5 period, no overrun             ─► time step back: more samples counted than time
                                                 allows (likely a bad FIFO read). Keep the edge
                                                 time, close the block, next block GAP with no
                                                 sample_index jump
  otherwise                                  ─► normal
```

- The step check waits until the period is measured: with the nominal 312.5 µs the first drains
  came within 2 µs of the threshold (the sensor runs 3 % fast).
- Seen once: SISMO-1 session 14, block 7, about 8 periods (≈2.4 ms), next to the only corrupt
  sample (257, 257, 257) in six sessions. Before the check it went unnoticed and threw off the
  next loss count. That is the "2.4 ms off its `sample_index`" SISMO_web saw at block 8.
- Readers need no change: they interpolate between block times, which spreads the error over the
  short block that was closed; later blocks are timed right.
- **Stale INT1 edges (measured, not a timing problem):** INT1 rises a second time in almost every
  drain (the FIFO drops to 15 and the next sample brings it back to 16 before the second read).
  An edge earlier than the end of the drain is ignored. The one risk is a real edge's interrupt
  delayed by more than one period: the stale edge would overwrite the capture and that drain
  would be one period late; the step check then closes the block. Not seen (largest edge minus
  prediction +2 µs over 2.2 million samples).

**What "node local time" is:** µs since boot, from TIMER2 (HFXO). The HFXO is kept on all the
time; the HFINT fallback is far less accurate. Every node timestamp starts in this domain.

---

## 3. From local time to block and preview times (node, built)

```
TIMER2 local µs ──► timebase_from_local() ──► t0_us of a block, and t_us of a preview frame
                     today:  identity, TIME_SYNCED clear (µs since boot)
                     step 9: local → receiver UTC (§6), TIME_SYNCED set
```

- **Flash blocks:** 676 samples each (≈205 ms at 3296 Hz). The header holds `t0_us`, the time of
  the block's first sample. It is **computed from** an INT1 edge, not the captured TIMER2 value
  itself: a block holds 42.25 drains of 16 samples, so its first sample can be anywhere in a
  drain.

  ```
  t0_us = timebase_from_local( t_edge + (k − 15) × period )

    t_edge   TIMER2 capture of the INT1 edge of the drain holding the block's first sample
    k        place of that sample in the drain: 0–15 (a little more if samples arrived
             during the FIFO read)
    period   measured sample period (§2), not the nominal rate
  ```

  - Each drain is anchored to its own edge, so errors **never add up** from block to block. The
    extrapolation is at most 15 periods (≈4.5 ms) at a rate known to about 0.05 ppm: under 1 ns.
  - Exceptions (§2): after an overrun the drain is timed from "now" (`ts_capture_now()`) instead
    of the edge; after a missed edge it continues from the previous drain's prediction.
  - Code (SISMO_node): `t_edge − 15 × period` in `src/sampling/sampling.c`, then + period per
    sample in `prv_emit()`. `log_store_append()` (`src/log/log_store.c`) also adds
    `i × 1e6 / rate_hz` at the **nominal** rate for a block starting inside an append; today that
    term is always 0, because the recorder splits its chunks at block boundaries. A change to that
    chunking would let the nominal rate (3 % off) into `t0_us` (to fix in SISMO_node if it ever
    matters).
- **The `rate_hz` in the header is nominal** (1600 or 3200). Readers time sample *i* by
  interpolating between this block's `t0_us` and the next block's (log_format.md 3.3), never as
  `t0_us + i / rate_hz`.
- **Preview frames** take their times from the same sample chunks (`t_first_us` of each chunk), so
  block and preview times are on the **same** time base (§7).
- **`timebase_from_local()` is the single place where step 9 plugs in the sync**
  (SISMO_node `src/timesync/timebase.h`). It is a converter only: it takes a moment in local time (µs since
  boot, TIMER2) and returns the **same moment** on the base the node reports, plus a `synced`
  flag. It never reads a clock: for sample times the input comes from the INT1 edge (the formula
  above), and when the block is written or the frame sent plays no part. Every node time goes
  through it, from two callers only:
  - `prv_emit()` (`src/sampling/sampling.c`): `t_first_us` of each sample chunk, from which the
    block `t0_us` and the preview times come;
  - `prv_now_us()` (`src/protocol/proto_service.c`): `GET_TIME` `now_us` and a session's
    `start_us`.

  Today it returns its input unchanged, `synced` = false. In step 9 only its body changes: it
  applies the offset and rate fitted from the beacons (§6), `utc = local + offset + rate ×
  (local − t_ref)`, and sets `synced` once the node is locked. The sampling, recorder, log store,
  block format (`t0_us`, `TIME_SYNCED` already exist), preview and protocol code do not change.
  The mapping is applied to the first sample of each chunk, and the rest of the chunk follows at
  the local measured period, so the sync's rate correction is left out within a chunk: a chunk
  lasts a few ms, and a 20 ppm slew over 5 ms is 0.1 µs.
- **One clock for every node time (built, decided 2026-12-25).** `GET_TIME` (`now_us`) and a
  session's `start_us` read the same TIMER2 base, through `sampling_local_us()`: the 32-bit timer
  value, with the uptime clock used only to choose its 71.6 min wrap (`timebase_extend_us()`).
  Before, `GET_TIME` read the uptime clock (LFXO), 2.0 s away from the sample times after 38 h on
  SISMO-1. The step-9 sync code uses this base too; anchor times reach it through the LFXO↔HFXO
  tie of §6 (a).

---

## 4. GPS time to the receiver clock (proposed)

### 4.1 The path GPS time takes

```
 GPS module        UART (NAV-PVT)        ZUBoard backend         USB          Receiver
 epoch at  ──────► message arrives ────► knows: "epoch T was ──► R_SET_TIME ─► arrival stamped
 T (exact,         some ms later         at least d ago"         (≈1 ms)      on RTC0 in the
 every 100 ms)     (latency varies)      sends utc_us = its                    USB receive
                                         estimate of UTC when                  callback
                                         the frame arrives
```

- The u-blox MIA-M10Q sends UBX-NAV-PVT at 10 Hz. Each message describes a navigation epoch at an
  exact GPS time, but it leaves the module some ms later. That latency is not fixed.
- The backend sends one GPS sample a second (`R_SET_TIME` mode 1). `utc_us` is its best estimate of
  UTC at the moment the receiver will get the frame: the epoch time, plus the time elapsed since
  the message arrived, plus a fixed latency estimate.
- The receiver stamps the arrival in the USB receive callback, on its controller clock (RTC0, read
  through RTC1 plus a fixed offset: one crystal drives both).
- Every delay on this path **adds** time; none removes it. That is why the receiver filters with
  the **lower envelope** (the smallest offsets).
- **This path limits only absolute UTC, never node-to-node sync**: all nodes follow the same
  receiver clock. Expected UTC accuracy: a few ms with NAV-PVT, to measure. The GPS module's PPS pin
  wired to the XIAO would give µs (possible later, relay_protocol.md 7).

### 4.2 The receiver's clock model

```
receiver_utc(t) = u0 + (t − t0) × (1 + r)          t = RTC0 controller time, µs

 step:  change u0            (allowed only before beacons, or while no node records)
 rate:  change r             (slew: a temporary change of r, capped in ppm)
```

The receiver never "sets a register". Its UTC is a formula on RTC0, so converting any controller
timestamp (an anchor point, a USB arrival) is exact arithmetic.

### 4.3 The locking mechanism (like a PLL)

```
   GPS samples, 1/s, each with the module's quality (NAV-PVT, NAV-TIMEUTC)
                                                   │
             quality gate: 2 good / 1 usable / 0 not usable (RP-13)
               0 ─► measured and logged, never applied; counts as GPS lost
                                                   │ 1 or 2
                    offset_k = receiver_utc(arrival_k) − utc_us_k
                                                   │
                                   lower envelope: min of each 5 samples
                                                   │
         ┌──────────────┐   20 s    ┌──────────────┐  stable   ┌──────────────┐
 R_SET_  │ 1 ACQUIRE    │ ────────► │ 1 LOCK       │ ────────► │ 2 LOCKED     │
 TIME ──►│ line fit:    │           │ PI loop,     │           │ (track)      │
 mode 0  │ step u0, set │           │ slew ≤ 50 ppm│           │ PI slower,   │
 after   │ r at once    │           │ τ ≈ 30 s     │           │ slew ≤ 5 ppm │
 10 good └──────────────┘           └──────────────┘           └──────┬───────┘
 in a row no beacons                 no beacons          beacons start │ a node records,
 (else                                                                 │ GPS lost (5 s), or
 GPS_NOT_READY)                                          ┌─────────────▼─────┐ mean of 10
                                                         │ 3 HOLDING          │ points > 1 ms
                                                         │ r frozen, samples  │
                                                         │ only measured      │
                                                         └────────────────────┘
                                             GPS lost ends after 10 good samples in a row
```

**GPS quality gate** (decided by Denis 2026-12-28, `relay_protocol.md` section 7, RP-13). The
receiver grades every GPS sample from the module's own fields, which the backend copies into
`R_SET_TIME`:

| Grade | Flags (all needed for 1 and 2) | Fix | Satellites (`numSV`) | `tAcc` |
| --- | --- | --- | --- | --- |
| 2 good | NAV-PVT `validDate`, `validTime`, `fullyResolved`, `gnssFixOK`; NAV-TIMEUTC `validUTC` (leap seconds known) | 3D (3), or GNSS + dead reckoning (4) | ≥ 6 | ≤ 1 µs |
| 1 usable | Same | Same | ≥ 4 | ≤ 10 µs |
| 0 not usable | Anything else | | | |

- Starting needs 10 good samples in a row (10 s); keeping needs usable ones. The two levels are
  hysteresis: start on a strong fix, keep going when a few satellites hide behind a building.
- `validUTC` is from NAV-TIMEUTC because NAV-PVT has no "leap seconds known" flag: before the
  module knows them, its UTC can be off by whole seconds.
- The gate checks the module's time (tens of ns), not the message latency or USB delay (a few ms
  together, handled by the lower envelope).

| State | What the clock does | GPS samples | Beacons |
| --- | --- | --- | --- |
| 0 not set | Nothing | Graded and counted (10 good in a row allow mode 0) | None (grab mode, §10) |
| 1 locking: acquire | Line fit over 20 s, then step and rate set at once | Applied if usable or good | None |
| 1 locking: lock | PI, slew only; locked when the mean of the last 10 points is under 200 µs and r moved < 1 ppm in 30 s | Applied if usable or good | None |
| 2 locked | PI, slower, slew ≤ 5 ppm | Applied if usable or good | Sent |
| 3 holding | Runs at its last rate, unchanged | Measured, logged, not applied | Sent |
| 4 free-running | Host clock (no GPS), never corrected | Measured, not applied | Sent |

- **Why hold while recording:** two loops on top of each other (receiver on GPS, nodes on the
  receiver) could interact. The receiver crystal is steady over minutes, and node-to-node sync does
  not depend on GPS at all.
- **Loss of lock** (mean of the last 10 envelope points above 1 ms): while recording it only sets
  a flag, so the session's UTC is known to be off. With no node recording, the receiver goes back
  to locking, sized by the latest point: a slew up to 10 ms (beacons go on), a step above it
  (new `epoch`, beacons off until locked again). Decided 2026-12-29.
- All numbers are starting values (TS-2), set in R6 from measurements.

**The loop, step by step.** How a GPS sample that passed the gate ends up correcting the clock.

1. **Lower envelope: the lowest of each 5 samples.** A GPS time reaches the receiver late,
   delayed by the ZUBoard software and USB (about 0.3 to 3 ms, changing from one sample to the
   next). So `offset_k = true clock error + delay_k`. The delay is never negative, so the sample
   with the smallest offset has the least delay and is the closest to the truth. The receiver
   keeps the lowest of each 5 samples (5 s) as one envelope point and drops the other 4. What
   remains is the smallest delay, which the loop takes for zero. The receiver therefore runs
   behind true UTC by about that much (about 0.75 ms in the simulation of `tests/rclock`). This
   is the same for every node, so it does not change node-to-node sync.
2. **Acquire, 20 s.** The first setting steps the clock to GPS time, but the receiver does not
   yet know its crystal error (for example +20 ppm, so 20 µs gained every second). It fits a
   straight line through the envelope points of 20 s. The slope is the crystal error: `r` is
   corrected by it, and the clock is stepped once more to the line. This is a rough estimate,
   refined in the next stage.
3. **Lock, then track.** A PI loop corrects the clock from each envelope point. It has two
   settings: lock, fast, to remove the remaining error quickly (beacons start once locked); then
   track, slow, which smooths the noise better and follows the slow drift of the crystal (with
   temperature, for example).
4. **τ, the time constant: 30 s in lock, 120 s in track.** τ is about how long the loop takes to
   remove an error. A short τ corrects quickly but follows the noise more; a long τ is smoother
   but slower. At each point the loop makes two corrections: a lasting one to its estimate of the
   crystal rate (integral term), and a temporary extra rate that pulls the remaining offset back
   to zero (proportional term). The two are set for critical damping: the offset comes back to
   zero without overshooting.
5. **Slew cap: 50 ppm in lock, 5 ppm in track.** The loop never jumps the clock; it runs it a
   little faster or slower until the offset is gone. The cap limits that extra rate. At 50 ppm
   the clock corrects at most 50 µs per second, so a 1 ms error takes at least 20 s. At 5 ppm it
   corrects at most 5 µs per second, so 1 ms takes at least 200 s. The nodes follow the receiver
   through the beacons, so a gentle slew means they never see a jump. In track, the noise often
   asks for more than 5 ppm, so the extra rate sits at +5 or −5 ppm much of the time; averaged
   over 10 minutes, the rate is right to about 0.2 ppm (simulation).

```
first setting ─► step ─► acquire 20 s ─► lock (τ 30 s, ≤ 50 ppm) ─► track (τ 120 s, ≤ 5 ppm)
                         (fit the rate)   locked → beacons start
```

---

## 5. The BLE clocks and where each side stamps (proposed, option D)

### 5.1 What a connection event is

BLE links run in **connection events**, one every connection interval (15–30 ms on our links). The
central (receiver) opens each event by transmitting at an exact time: the **anchor point**. The
peripheral (node) listens for it. Both count events from the connection's start, so **event N means
the same radio moment on both sides**.

```
Receiver radio:  ┃TX┃rx┃          ┃TX┃rx┃          ┃TX┃rx┃          ...
                  ▲                ▲                ▲
              anchor N-1       anchor N         anchor N+1     (one per interval, 30 ms apart)
Node radio:      ┃RX┃tx┃          ┃RX┃tx┃          ┃RX┃tx┃
                  ▲                ▲                ▲
              same instants, seen by the node (+ a few µs fixed: air and radio receive delay)
```

### 5.2 Where each side stamps, through its stack

```
            RECEIVER (one core)                                   NODE (two cores)
 ┌───────────────────────────────────┐            ┌─────────────────────────────────────────────┐
 │ Radio TX starts event N           │  ── air ─► │ Radio RX of event N's first packet          │
 │        │                          │            │        │                    NETWORK CORE    │
 │ SoftDevice Controller:            │            │ SoftDevice Controller:                      │
 │  anchor_us(N) on RTC0, ≈1 µs      │ STAMP      │  anchor_us(N) on net RTC0, ≈1 µs     STAMP  │
 │        │ HCI vendor event         │            │        │ HCI vendor event                   │
 │        ▼ (same chip, ms later)    │            │        ▼ over IPC to the app core (late, OK)│
 │ central.c: keep (N, anchor_us)    │            │────────┼─────────────────────── APP CORE ───│
 │  per link                         │            │ timesync: ring of (N, anchor_us), ≈ 4 s     │
 │        │ once a second            │            │        │                                    │
 │        ▼                          │            │        │   App RTC0 mirrors net RTC0        │
 │ T = receiver_utc(anchor_us(N))    │            │        │   (started by the same IPC event)  │
 │ SYNC_BEACON {N, T, epoch, ...}    │            │        │                                    │
 │        │ GATT write, any delay    │ ── BLE ──► │ SYNC_BEACON arrives (10–100 ms later)       │
 └────────┴──────────────────────────┘            │ look up N in the ring ─► anchor_us(N)       │
                                                  │ convert to TIMER2 µs (§6) ─► t_node(N)      │
                                                  │ pair: (t_node(N), T)                        │
                                                  └─────────────────────────────────────────────┘
```

- **Stamped by the controller, not by software:** each side's controller records when the event
  actually happened on air, at about 1 µs. Software delays later in the chain (HCI, IPC, GATT,
  queues, retries) change only **when** the numbers arrive, never the numbers themselves.
- **The beacon describes the past:** "event N was at receiver time T". It may arrive late, or in a
  later event. It is still exact.
- **Fixed bias:** the node's anchor is the receiver's plus the radio receive delay and the air
  (3 ns per metre). That is a few µs, the same for every node (same chip, same PHY), so it cancels
  between nodes.
- **Download or interval change:** no effect. The match is by event number, not by time since
  sending.
- **Lost packet:** if the node missed event N, it has no anchor N and skips that beacon. The next
  one comes 1 s later.
- This is how Nordic's `conn_time_sync` sample works (NCS v3.4.3), with a few µs between a central
  and its peripherals.

### 5.3 Compared with stamping at the queue (option B, RD-4)

```
Option B:  receiver stamps T when it queues the beacon
           T ──► [ host queue ][ wait for next event: 0–30 ms ][ air ][ IPC ][ GATT ] ──► node reads "now"
                 └──────────────────── all of this looks like clock offset ─────────────┘

Option D:  both controllers stamp the same event N
           T(N) ── exact ──► beacon carries it; transport delay irrelevant ──► node pairs it with N
```

---

## 6. The node's synced clock (proposed, node step 9)

The node has anchor times on its LFXO (RTC0 domain), but its samples are timed on HFXO (TIMER2).
Two crystals, so one more tie:

```
 (a) LFXO ↔ HFXO tie, each beacon:   app RTC0 COMPARE event ─► DPPI ─► TIMER2 CAPTURE
                                      exact pair (rtc_us, timer2_us); line fit over recent pairs
 (b) anchor_us(N) (RTC0 domain) ──(a)──► t_node(N) on TIMER2
 (c) pairs (t_node(N), T(N)) ──► fit: receiver_utc ≈ a + b × timer2_us
 (d) timebase_from_local(local) = a + b × local, TIME_SYNCED set
```

| State (`sync_state`) | What the node does | Starting values |
| --- | --- | --- |
| 0 none | Local time, `TIME_SYNCED` clear | — |
| 1 acquiring | After 3 beacons: fit offset and rate, step allowed (not recording) | 3 s |
| 2 locked | Line fit over the last 16 pairs; locked when residuals < 20 µs RMS and the rate moves < 0.5 ppm over 8 beacons | 16 s window |
| — recording, started synced | Same fit, corrections slewed only (≤ 20 ppm), never a step, so `t0_us` never jumps | |
| — recording, started unsynced | Stays on local time, `TIME_SYNCED` clear, to the end of the session. Beacons measured (pairs fitted), never applied | |
| — no beacons | Holdover at the last rate; "locked" clears after 60 s. In a synced session `TIME_SYNCED` stays set; blocks begun after 5 min also get `SYNC_DEGRADED`, and every later block of the session too, even if beacons return | Set after measuring drift |
| — new `epoch` | Receiver clock stepped: drop the sync, acquire again (only allowed when not recording) | |
| — new `boot_id` | Receiver rebooted, new clock. Not recording: drop the sync, acquire again. Recording: ignored (beacons measured only), the session stays in holdover on the old clock; acquire after the stop | |

**A session keeps the time base it started on, for every block, until it stops** (decided by
Denis 2026-12-28; node changes, `timesync.md` sections 5 and 6):

```
 REC_START or REC_START_ALL
        │
   node locked? ── yes ──► start, every block TIME_SYNCED, tracked by slew
        │                         └─ > 5 min without beacons: later blocks also SYNC_DEGRADED, to the end
        │                         └─ beacons with a new boot_id (receiver rebooted): ignored
        no
        │
   allow_unsynced set? ── no ──► NOT_SYNCED: the host warns "not locked to the receiver
        │                        clock" and asks the user; on OK it resends with the flag
        yes
        │
   start now (a future start_at_us is refused anyway): every block local time, TIME_SYNCED
   clear; beacons measured only, so the node is locked as soon as the session stops
```

`REC_START_ALL` with a future `start_at_us` is accepted only when locked (`NOT_SYNCED` otherwise),
so all four nodes start from the same clock. Sent to every node (0xFF), it starts all or none: the
receiver first checks that every ready node is locked (`NOT_ALL_SYNCED` otherwise, nothing sent;
`relay_protocol.md` RP-14). It reports each node's `sync_state` to the host.

---

## 7. Preview and raw data: what differs

Both come from the same sample chunks, so both carry times on the **same** time base as the flash
blocks. What differs is what is done to the samples and how the times are used.

```
ADXL313 ─► FIFO ─► sampling thread ─► chunks {t_first_us, period, samples}
                                         │
          ┌──────────────────────────────┼───────────────────────────────┐
          ▼                              ▼                               ▼
   FLASH BLOCKS (recorded)        PREVIEW_FFT (live)              PREVIEW_RAW (live)
   full rate, every sample        2048-sample Hann windows        low-pass + decimate
   t0_us per block (676 s.)       t_us = first sample of window   to 100/200/400 Hz
   rate_hz nominal                rate_mhz measured (RD-5)        t_us = first output sample,
   → interpolate between blocks   bins at k × rate_mhz/1000/2048  filter delay (≈105 ms at
                                                                  200 Hz) already subtracted
          │                              │ BLE notify, through the receiver or straight to the PC
          ▼                              ▼
   Download later (bulk)          Times unchanged by the relay: stamped at the source
```

| | Flash blocks (raw recording) | Preview FFT | Preview raw |
| --- | --- | --- | --- |
| Time base | Same (local, or receiver UTC once synced) | Same | Same |
| Time given | `t0_us` of each 676-sample block | `t_us` of the window's first sample | `t_us` of the first output sample |
| Rate given | Nominal `rate_hz`; real rate from consecutive `t0_us` | Measured `rate_mhz` in every frame | Measured `rate_mhz`; output rate = `raw_rate_hz` × `rate_mhz` / (1000 × `rate_hz`) |
| Per-sample time | Interpolation between blocks | Not needed (a spectrum covers its window) | `t_us` + m / real output rate |
| Filter delay | None | None (window time) | Subtracted on the node |
| Transport delay | Irrelevant (download later) | Irrelevant to the time once synced (stamped at the source); 21 ms median from the end of the window to the page (PC Bluetooth) | 20 ms median from node to page (PC Bluetooth) |
| Losses | None (flash) | Possible: the receiver drops preview if USB is full; `frame` counter shows gaps | Same; 0 lost in 4,120 samples over 20 s (PC Bluetooth) |
| During a download | Being read | Paused (P-4) | Paused |
| Gets the offline UTC correction (§8) | Yes: SISMO_web flash replay and export, PC tool | Only if the backend applies it; live display uses times as received | Same |

**Measured gap between preview and flash (SISMO-1, 2026-12-25):** UTC from the preview's arrival
times is 100–125 ms later than UTC from `GET_TIME`, and in replay the flash comes 100–114 ms
before the recorded preview. That is the preview's own delay (filtering, batching, BLE). Likely
most of it is the raw filter delay (≈105 ms at 200 Hz): `t_us` already has it subtracted, so the
last sample of a frame is known only that long after it happened, and an arrival-time offset
carries it (not measured separately). Once the nodes are synced this no longer matters: the
times come from the node clock, not from arrival.

**Do the preview and the recording line up?** Yes, to within the node's own timing (µs): same
chunks, same `timebase_from_local()`. A preview frame from node 1 and one from node 3 with the same
`t_us` describe the same moment, to within the sync error (§9).

---

## 8. Correction and recovery in the backend and the PC tool

### 8.1 Recorded sessions (PC tool `sismo_dl.py` and SISMO_web flash replay, built)

```
download blocks ─► check CRC ─► per-sample time: interpolate t0_us(k) … t0_us(k+1)
                                       │
                                       ├─ rate fit per node (diagnostic: real Hz, drift)
                                       ├─ resample all nodes onto one common time grid
                                       └─ export CSV, or SISMO_web replay (t0 + measured fs_hz)
```

- **Block time is the reference, never sample count.** A node 1 % fast has 38,400 more samples after
  20 min. It still lines up, because every block says when its first sample was.
- **Gaps** (`GAP` flag, lost samples): the next block's `t0_us` restarts the timeline exactly.
- **SISMO_web flash replay and export** (contract 1.13 to 2.3, built) do the same per-sample
  interpolation. A block followed by a hole keeps the local rate of the blocks before it. They
  put the node times on UTC (§8.4), then low-pass and resample in one step onto a 2000 Hz grid of
  whole multiples of 1/2000 s (Kaiser kernel taken at each grid time from the samples' own
  times), so every node has the same sample times. A hole is never bridged. The CSV export keeps
  every sample at full rate with `t_node_s` and `t_utc_s`, without resampling.

### 8.2 Absolute UTC correction afterwards (RP-11)

While recording, the receiver holds its clock but **keeps measuring** GPS. Every `R_SET_TIME`
answer gives `offset_us` (receiver clock − GPS), and the backend logs it with the session:

```
offset (µs)
  +300 ┤                    ╭──╮            measured every second while holding
  +100 ┤        ╭───────────╯  ╰────╮       (receiver crystal drift vs GPS)
     0 ┼────────╯                   ╰──── recording ────
  −100 ┤
       └──────────────────────────────────────────────► session time
```

- **Node-to-node alignment needs none of this:** all nodes follow the same receiver clock.
- **Lining up with the GPS track** (speed, position): subtract that curve from the node times. The
  PC tool does it offline, and interpolates across a GPS gap. At 120 km/h, 1 ms is 3.3 cm.
- **Host-clock sessions** (no GPS): the same curve exists from the moment GPS comes back, so their
  UTC can be fixed afterwards too.

### 8.3 Live (backend, SISMO_web)

**Today, PC Bluetooth without the receiver (`--source ble`, built).** Node times are µs since
boot, so the backend maps them to UTC from the PC arrival times:

```
offset = min over events (arrival_PC − node time of the event's last sample)   ← least delayed
t_utc  = node t_us / 1e6 + offset                                               (reset if node
                                                                                 time goes back)
```

- `status.accel_time_synced` is false and the page shows "Accel time: PC clock". The wheel comes
  from `GET_IDENTITY`; a node with no wheel, or a wheel already connected, is refused.
- Between nodes this is a few ms off (SISMO_web contract; each node's least-delayed event is
  different), and against UTC it is late by the preview's own delay (§7). Fine for each wheel's
  spectrum, not for phase.

**With the receiver (proposed, R6).** Preview events arrive tagged with their node (relay
envelope); the backend maps node to wheel (`R_GET_STATUS`) and, once synced, uses each frame's
`t_us` as `t` (`spectrum`) or `t0` (`accel`) directly. Before sync, or in grab mode, it falls back
to arrival times as above, labelled as such.

### 8.4 Flash data on UTC today: `GET_TIME` at start and stop (SISMO_web, built)

Until the nodes are synced, a page recording with "Node flash" writes a `node_record` line per
node when it starts and stops:

```
 PC time before ──► GET_TIME ──► node_time_us ──► PC time after        × 3 tries,
                                                                        shortest round trip kept
 node time ↔ UTC point = (node_time_us, middle of the two PC times)    ± half the round trip
```

- Round trip 31–60 ms measured, so each point is known to about ±15–30 ms.
- Start and stop give two points: a straight line between them (it follows the node vs PC clock
  drift) if the line's slope is within 100 ppm; otherwise the mean of the two offsets, with no
  drift (on a short session the ± tens of ms tilt the line by thousands of ppm).
- Sessions from node firmware before `abb8106` (`GET_TIME` on the uptime clock) use the preview
  offset less 0.11 s instead, shown as "approximate time" (10–30 ms off).
- This works because `GET_TIME` is on the sample clock (§3). Its limit is the BLE round trip: a
  few tens of ms between nodes, against about 10–20 µs with R6 (§9).

---

## 9. Error budget (option D, expected; to measure with the wire, TS-6)

| Source | Size | Between nodes? |
| --- | --- | --- |
| INT1 capture (hardware) | < 1 µs | Yes, tiny |
| First-sample time (15 × period; the rate wanders up to 110 ppm, so 15 × 303 µs × 110 ppm) | < 0.5 µs | Yes, tiny |
| Anchor stamp, each side | ≈ 1 µs | Yes |
| Fixed radio receive delay | A few µs | No: same for all nodes |
| LFXO ↔ HFXO tie on the node | ≈ 1 µs (expected) | Yes |
| Fit noise and drift between beacons (1/s, rate known to ≈0.5 ppm) | < 5 µs | Yes |
| Holdover, 60 s without beacons at 1 ppm | ≈ 60 µs | Yes, only then |
| **Total between two nodes** | **≈ 10–20 µs normal, < 100 µs in holdover** | Target 1 ms: met with margin |
| Receiver to UTC (NAV-PVT over UART, USB) | A few ms (to measure), µs with PPS | No: common to all nodes |

At 15 Hz, 20 µs is 0.1° of phase: phase between wheels becomes usable if it is ever wanted (RD-4
did not require it).

**Today, before R6 (PC Bluetooth, built):**

| Data | How it gets UTC | Error |
| --- | --- | --- |
| Live preview | Least-delayed arrival on the PC (§8.3) | A few ms between nodes; late by the preview's delay (100–125 ms) against UTC |
| Flash, replay and export | `GET_TIME` at start and stop (§8.4) | ±15–30 ms per node, so up to a few tens of ms between nodes |
| Flash, older firmware | Preview offset − 0.11 s | 10–30 ms, "approximate time" |
| Within one node | Block times, interpolated | ≈ 15 µs (unchanged) |

---

## 10. Without a clock, and when things fail

| Situation | What happens | Times in the data |
| --- | --- | --- |
| PC Bluetooth, no receiver (SISMO_web `--source ble`, built) | No beacons; the backend reads `GET_TIME` at the start and stop of a recording. Once `allow_unsynced` exists (node step 9), each start needs the user's confirmation | Each node: µs since its boot, `TIME_SYNCED` clear; put on UTC by the backend (§8.3, §8.4), tens of ms between nodes |
| Grab mode: no `R_SET_TIME` (RP-12) | No beacons. `REC_START` or `REC_START_ALL` with "start now", after the user confirms (`allow_unsynced`) | Each node: µs since its boot, `TIME_SYNCED` clear; exact per node, not comparable between nodes |
| No GPS: host clock (mode 2, RP-9) | Free-running, beacons sent | Nodes synced to each other as usual; UTC as good as the host clock, session labelled |
| GPS lost during a drive | Receiver holds (bit 1), beacons go on | Nodes unaffected; UTC curve has a gap, interpolated (§8.2) |
| Receiver reboots | Beacons stop, then come back with a new clock and a new `boot_id` | Not recording: nodes drop the sync and acquire the new clock. Recording: the new clock is ignored; a synced session stays on the old receiver time at the last rate, `TIME_SYNCED` set, `SYNC_DEGRADED` after 5 min, to its end |
| One node loses its link | That node holds over; reconnects in about 1.5 s (R5) | Its `t0_us` stays on the synced base within the holdover error |
| Node reboots | Local time restarts at 0; acquires again from beacons | A session started before the lock (with the user's confirmation) stays on local time to its end, `TIME_SYNCED` clear |
