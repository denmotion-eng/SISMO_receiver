# SISMO clocks — how every timestamp is made (current timing spec)

**Status (2026-12-24):** explanation for Denis. It describes the whole chain from accelerometer
sample to backend, with the sync method proposed in `timesync.md` (option D, stamp the connection
event; proposal TS-1, not decided). Every part is marked **built** (it runs in the firmware today)
or **proposed** (R6 and node step 9). The numbers come from bench measurements unless marked
"expected".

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
```

| Clock | Where | What it times | Accuracy |
| --- | --- | --- | --- |
| GPS (UTC) | Satellites, through the u-blox module | Absolute time | ns at the module; the path to the ZUBoard adds delay (§4) |
| ZUBoard Linux clock | Backend | Arrival times of GPS messages | Not trusted for UTC (rule RP-5) |
| Receiver LFXO | XIAO | BLE controller clock, the receiver's UTC model | ±50 ppm raw; corrected from GPS (§4) |
| Node LFXO | Each node | Node BLE controller clock | ±20–50 ppm; follows the receiver (§6) |
| Node HFXO | Each node | TIMER2: sample timestamps | Within 14 ppm of the node LFXO (measured on the DK) |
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

**What "node local time" is:** µs since boot, from TIMER2 (HFXO). The HFXO is kept on all the
time; the HFINT fallback is far less accurate. Every node timestamp starts in this domain.

---

## 3. From local time to block and preview times (node, built)

```
TIMER2 local µs ──► timebase_from_local() ──► t0_us of a block / t_us of a preview frame
                     today:  identity, TIME_SYNCED clear (µs since boot)
                     step 9: local → receiver UTC (§6), TIME_SYNCED set
```

- **Flash blocks:** 676 samples each (≈205 ms at 3296 Hz). The header holds `t0_us`, the time of
  the block's first sample. Each block's `t0_us` is computed from an INT1 edge, so errors **never
  add up** from block to block.
- **The `rate_hz` in the header is nominal** (1600 or 3200). Readers time sample *i* by
  interpolating between this block's `t0_us` and the next block's (log_format.md 3.3), never as
  `t0_us + i / rate_hz`.
- **Preview frames** take their times from the same sample chunks (`t_first_us` of each chunk), so
  block and preview times are on the **same** time base (§7).
- `timebase_from_local()` is the single place where step 9 plugs in the sync. Its callers do not
  change.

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
                    GPS samples, 1/s ─► offset_k = receiver_utc(arrival_k) − utc_us_k
                                                   │
                                   lower envelope: min of each 5 samples
                                                   │
         ┌──────────────┐   20 s    ┌──────────────┐  stable   ┌──────────────┐
 R_SET_  │ 1 ACQUIRE    │ ────────► │ 1 LOCK       │ ────────► │ 2 LOCKED     │
 TIME ──►│ line fit:    │           │ PI loop,     │           │ (track)      │
 mode 0  │ step u0, set │           │ slew ≤ 50 ppm│           │ PI slower,   │
         │ r at once    │           │ τ ≈ 30 s     │           │ slew ≤ 5 ppm │
         └──────────────┘           └──────────────┘           └──────┬───────┘
          no beacons                 no beacons          beacons start │ a node records,
                                                                       │ GPS lost (5 s), or
                                                         ┌─────────────▼─────┐ offset > 1 ms
                                                         │ 3 HOLDING          │ for 5 samples
                                                         │ r frozen, samples  │
                                                         │ only measured      │
                                                         └────────────────────┘
```

| State | What the clock does | GPS samples | Beacons |
| --- | --- | --- | --- |
| 0 not set | Nothing | — | None (grab mode, §10) |
| 1 locking: acquire | Line fit over 20 s, then step and rate set at once | Applied | None |
| 1 locking: lock | PI, slew only; locked when \|offset\| < 200 µs for 10 points and r moved < 1 ppm in 30 s | Applied | None |
| 2 locked | PI, slower, slew ≤ 5 ppm | Applied | Sent |
| 3 holding | Runs at its last rate, unchanged | Measured, logged, not applied | Sent |
| 4 free-running | Host clock (no GPS), never corrected | Measured, not applied | Sent |

- **Why hold while recording:** two loops on top of each other (receiver on GPS, nodes on the
  receiver) could interact. The receiver crystal is steady over minutes, and node-to-node sync does
  not depend on GPS at all.
- **Loss of lock** (offset > 1 ms for 5 samples): while recording it only sets a flag, so the
  session's UTC is known to be off. With no node recording, the receiver goes back to locking.
- All numbers are starting values (TS-2), set in R6 from measurements.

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
| — recording | Same fit, corrections slewed only (≤ 20 ppm), never a step, so `t0_us` never jumps | |
| — no beacons | Holdover at the last rate; "locked" clears after 60 s; `TIME_SYNCED` kept up to 5 min | Set after measuring drift |
| — new `epoch` | Receiver clock stepped: drop the sync, acquire again (only allowed when not recording) | |

`REC_START_ALL` with a future `start_at_us` is accepted only when locked (`NOT_SYNCED` otherwise),
so all four nodes start from the same clock.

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
          │                              │ BLE notify, through the receiver, to the backend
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
| Transport delay | Irrelevant (download later) | Irrelevant to the time (stamped at the source); about 0.1–1 s late to the screen | Same |
| Losses | None (flash) | Possible: the receiver drops preview if USB is full; `frame` counter shows gaps | Same |
| During a download | Being read | Paused (P-4) | Paused |
| Gets the offline UTC correction (§8) | Yes, PC tool | Only if the backend applies it; live display uses times as received | Same |

**Do the preview and the recording line up?** Yes, to within the node's own timing (µs): same
chunks, same `timebase_from_local()`. A preview frame from node 1 and one from node 3 with the same
`t_us` describe the same moment, to within the sync error (§9).

---

## 8. Correction and recovery in the backend and the PC tool

### 8.1 Recorded sessions (PC tool `sismo_dl.py`, built for one node; multi-node with R6)

```
download blocks ─► check CRC ─► per-sample time: interpolate t0_us(k) … t0_us(k+1)
                                       │
                                       ├─ rate fit per node (diagnostic: real Hz, drift)
                                       ├─ resample all nodes onto one common time grid
                                       └─ export CSV / SISMO_web replay (t0 + measured fs_hz)
```

- **Block time is the reference, never sample count.** A node 1 % fast has 38,400 more samples after
  20 min. It still lines up, because every block says when its first sample was.
- **Gaps** (`GAP` flag, lost samples): the next block's `t0_us` restarts the timeline exactly.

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

- **Preview events** arrive tagged with their node (relay envelope). The backend maps node to wheel
  (`R_GET_STATUS`) and uses each frame's `t_us` as `t` (`spectrum`) or `t0` (`accel`), converted to
  seconds.
- Before sync (or in grab mode), `t_us` is node boot time. The backend can stamp frames with its own
  arrival time instead, labelled as such.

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

---

## 10. Without a clock, and when things fail

| Situation | What happens | Times in the data |
| --- | --- | --- |
| Grab mode: no `R_SET_TIME` (RP-12) | No beacons. `REC_START` or `REC_START_ALL` with "start now" | Each node: µs since its boot, `TIME_SYNCED` clear; exact per node, not comparable between nodes |
| No GPS: host clock (mode 2, RP-9) | Free-running, beacons sent | Nodes synced to each other as usual; UTC as good as the host clock, session labelled |
| GPS lost during a drive | Receiver holds (bit 1), beacons go on | Nodes unaffected; UTC curve has a gap, interpolated (§8.2) |
| Receiver reboots | Beacons stop, then come back with a new clock | Nodes hold over; after the timeout they acquire again (not while recording: they keep holdover and `TIME_SYNCED` for up to 5 min) |
| One node loses its link | That node holds over; reconnects in about 1.5 s (R5) | Its `t0_us` stays on the synced base within the holdover error |
| Node reboots | Local time restarts at 0; acquires again from beacons | Blocks before sync have `TIME_SYNCED` clear |
