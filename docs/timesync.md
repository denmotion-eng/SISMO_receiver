# Time sync — design proposal (R6, with node step 9)

**Status: draft proposal for Denis (2026-12-24). Decided so far (2026-12-28): the recording
rules of section 5, the `REC_START` flags and `boot_id` of section 6, the GPS quality gate of section 4; 2026-12-29: sync method D (TS-1), the loop rules of section 4, the beacon schedule (TS-5, built), the node clock starting values (TS-3); 2026-12-30: node clock built (node 9c), wire measurement done (TS-6). The rest is not decided yet.** The proposals are
numbered TS-1 to TS-8 (section 9). The interface and the clock rules are already decided
(`relay_protocol.md` section 7, RP-5 and RP-9 to RP-12) and are not reopened. This document
proposes the method: how the nodes follow the receiver clock, and how the receiver clock follows GPS.

The whole clock chain, with pictures (ADXL313 and INT1, GPS, BLE stamps, preview against raw,
backend correction): [clocks.md](clocks.md).

References:
- node `docs/protocol.md` 5.5 (`SYNC_BEACON`, `GET_TIME`);
- node `docs/review_2026-12-20.md` RD-4 and its amendment;
- node handoff §11 (acquire, lock, track: the starting values);
- NCS sample `nrf/samples/bluetooth/conn_time_sync` (v3.4.3).

## 1. The problem in one picture

```
receiver clock ──► beacon written ──► BLE host + controller queue ──► next connection event ──► air
                                                                                                    │
node clock ◄── node app reads it ◄── IPC net core → app core ◄── node controller ◄──────────────────┘
```

In the method RD-4 chose (option B), the receiver puts its time in the beacon when it queues it. The
node reads that as the time "now". Everything between the two ends is delay, and the node cannot
see it:

- **Queue to air:** the beacon waits for the next connection event. That is 0 to 1 interval, so
  **0–30 ms** on our links (15 ms during a download), plus a repeat after any lost packet.
- **Radio to the node application:** the node controller, the IPC to the app core, and the GATT
  write handler. Probably 0.1–1 ms; measured in R6.

The constant part can be subtracted. The varying part (jitter) is what limits the sync. RD-4 assumed
"about 1 ms after filtering": keep the least-delayed beacons over a window.

A trap in B: with one beacon every 1.000 s and a 30 ms interval, the beacon lands in only 3
different phases of the interval (1000 / 30 = 33.3), so "the least-delayed beacon" is not always
near zero delay. B needs random timing (dither) on each beacon.

## 2. Better option: stamp the connection event, not the queue (TS-1, decided)

**Found while preparing R6:** both chips run Nordic's SoftDevice Controller. It can report, for every
connection event, the **anchor point**: the start of the event, on the controller's own clock, in µs,
with the **event counter**. Both ends of a link number the events the same way. Reports come every
interval on the central, and for every event with a packet received on the peripheral. Both ends
mark the same radio instant, so this is a common time reference over the air, with about 1 µs
jitter.

NCS ships a sample built on this: `conn_time_sync` (nRF52840 and nRF5340 app core, among others).
It reaches a few µs between a central and its peripherals and toggles LEDs together.

How SISMO would use it:

1. The receiver gets the anchor report for event *N* of a node's link. It converts that anchor time to
   its own UTC clock (section 4): `t_recv(N)`.
2. It sends a `SYNC_BEACON` carrying `(N, t_recv(N))`. When the beacon leaves, and how long it takes,
   **no longer matters**: it describes a moment in the past that both ends observed.
3. The node looks up its own anchor time for event *N* (a short ring of recent reports) and gets the
   pair `(t_node(N), t_recv(N))`, exact to a few µs.
4. The node fits its offset and rate from those pairs (section 5).

| | B: stamp at queue (RD-4) | **D: stamp the anchor (proposed)** |
| --- | --- | --- |
| Error per beacon | 0–30 ms (interval) + IPC | About 1–2 µs (anchor jitter, both ends) |
| After filtering | About 1 ms (RD-4 estimate, not measured) | Well under 50 µs expected (to measure) |
| Filter | Lower envelope over a long window, with dither | Plain fit; lock in seconds |
| Phase between wheels | 1 ms = 5.4° at 15 Hz | 50 µs = 0.3°: phase usable if ever wanted |
| Download or interval change | Changes the delay statistics | No effect (exact event counter) |
| Receiver work | Small | Anchor reports (4 links × 33/s, small), convert to UTC |
| Node work | Filter only | Net core: anchor reports on. App core: mirrored controller clock (as the sample does), and its tie to the block timer (section 5) |
| Node protocol | `SYNC_BEACON` as now | `SYNC_BEACON` gets `event_counter` (and `epoch`, needed anyway) |

D costs more on the node, but most of that code is in the Nordic sample. In return the sync is at
least 20 times better, and the filter is simpler. RD-4 rejected option A (radio beacons) because it
needed network-core firmware of our own. D does not: the stock `ipc_radio` image with two Kconfig
options (`BT_CTLR_SDC_CONN_ANCHOR_POINT_REPORT`, `MPSL_TRIGGER_IPC_TASK_ON_RTC_START`) is enough.

**TS-1, decided by Denis 2026-12-29:** use D, after the spike (TS-8). B stays the fallback if the spike shows a blocker on the node. Recorded in SISMO_node as an RD-4 amendment (`docs/review_2026-12-20.md`).
D amends RD-4, so it is a node decision: proposed in SISMO_node first.

## 3. Clocks on each side (facts, from the builds and the sample)

| | Receiver (XIAO nRF52840) | Node (nRF5340) |
| --- | --- | --- |
| Controller clock | RTC0 (owned by MPSL) on the 32.768 kHz crystal (`K32SRC_XTAL`, set to 50 ppm), µs in the reports | Net core RTC0, the same kind |
| App access to it | RTC1 (Zephyr system clock) counts the same crystal: a fixed offset to RTC0 (the sample measures it once) | App RTC0 started together with the net core's (IPC → DPPI, the sample's `controller_time_nrf53_app.c`) |
| Sample timestamps | — | TIMER2 at 1 MHz on HFXO, captured on INT1 (`ts_capture.c`) |

On the node, the anchor reports are on the LFXO clock and the block times on the HFXO TIMER2. These
are two different crystals, so they must be tied together (section 5).

## 4. Receiver clock (GPS loop) (proposal TS-2)

**The model:** `utc(t) = u0 + (t − t0) × (1 + r)`, where `t` is the controller clock in µs. Changing
the clock means changing `u0` (step) or `r` (rate). A slew is a temporary change of `r`, capped.
Converting an anchor time is exact arithmetic, with nothing read "now".

**GPS samples** (`R_SET_TIME` mode 1, one a second from the backend). The receiver stamps the
arrival on the controller clock in the USB receive callback, not in the relay thread (up to 100 ms
late). USB and host delays only add time, so the filter keeps the **lower envelope**: the smallest
offset in each 5-sample group. That removes one-off late samples (RP-10 already asks for that).

**GPS quality gate** (decided by Denis 2026-12-28, `relay_protocol.md` section 7, RP-13). Each
sample carries the module's own quality (NAV-PVT `fixType`, `numSV`, `tAcc`, validity flags, and
NAV-TIMEUTC `validUTC` for the leap seconds) and is graded good (≥ 6 satellites, `tAcc` ≤ 1 µs),
usable (≥ 4, ≤ 10 µs) or not usable. Acquire starts only after `M` = 10 good samples in a row;
not usable samples never enter the filter and count as GPS lost; leaving GPS lost needs `M` good
again. Host-tested with the rest of the loop (simulated fixes that degrade and recover).

| Phase (`clock_state`) | Method | Leaves when | Starting values |
| --- | --- | --- | --- |
| Acquire (1, locking) | Line fit of the envelope points over a window | 20 s of samples | Step `u0`, set `r` at once (no beacons yet) |
| Lock (1, locking) | PI loop on the envelope offset, slew only | Mean of the last 10 envelope points under 200 µs, and `r` moved < 1 ppm in 30 s | Time constant 30 s, slew ≤ 50 ppm |
| Track (2, locked) | Same PI, slower | Holding or loss of lock (RP-10) | Time constant 120 s, slew ≤ 5 ppm |
| Hold (3) | `r` frozen, samples only measured (RP-11) | No hold bit left | — |

- Beacons start at the first lock (RP-5). After that the receiver clock never steps, except by
  `R_SET_TIME` mode 0 or mode 2, or an automatic re-lock above `S` = 10 ms, all only while no
  node records (with an `epoch` change, section 6). After a step to GPS (mode 0 or automatic),
  beacons stop until the next lock; a slew keeps them (decided 2026-12-29).
- Loss of lock and the lock test use the filtered offset: the mean of the last 10 envelope points
  (about 50 s). One envelope point still scatters by hundreds of µs with NAV-PVT and USB delays.
  The size of a re-lock is the latest envelope point, so a sudden jump is corrected at once and
  in full (decided 2026-12-29).
- The track slew cap (5 ppm) keeps the clock the nodes follow smooth. Every node sees the same
  rate change. With D each node follows it within µs, so it adds no error between nodes.
- Host clock (mode 2, free-running): `u0` set once, `r` = 0, never corrected (RP-9).
- `T_gps` = 5 s, `E_max` = 1 ms (RP-10) and `S` = 10 ms are starting values.
- Error between nodes does not depend on GPS at all: all nodes follow this one clock. GPS quality
  only sets how close it is to true UTC: a few ms with NAV-PVT, to measure (the GPS message
  latency the backend estimates, plus the USB delay, `clocks.md` 4.1).
- Host-tested on `native_sim` with simulated GPS samples (delay noise, crystal drift, gaps, a
  jumped fix).

**Measured with real GPS (2027-01-01, SISMO_web step B): the loop never locks on NAV-PVT.** Full
report, figures, scripts and data: SISMO_web `docs/receiver-clock/gps-vs-pc-clock.md`.

- Two 8-minute runs through the same backend code from a rebooted receiver: the PC clock sent as
  GPS locked in 194 s (rate settled at −0.7 ppm); real GPS (MIA-M10Q, indoor antenna) did not
  lock in 468 s, its rate correction swinging from −233 to +91 ppm.
- The average sample noise is the same (204 and 233 µs rms before the loop steers); the
  difference is jumps of 1 to 7 ms in the samples. They come from the module's NAV-PVT timing:
  the delay from an epoch to its message falls in bands about 20 ms apart, the fastest band
  wanders by ±5 ms over tens of seconds, and about one message a minute comes 8–10 ms early.
  The host's "fastest read of the last 5 s" then jumps, and the lock phase (time constant 30 s,
  slew up to 50 ppm) takes each jump as an error of the receiver's clock.
- **Decided by Denis (2027-01-01): the host clock only for now** (mode 2, set once by SISMO_web;
  GPS samples still sent as mode 1, measured only, so RP-11's offset curve is kept). The sync
  between nodes does not depend on the source, and the host clock's drift (22–25 ppm here) only
  shifts node data against the GPS track over recordings of minutes (64 MB of flash per node).
- **To check with the 4 nodes and the ZUBoard:** (1) the host's own clock steered slowly by GPS
  in the backend, sent as GPS samples (a smooth input, like the PC clock); (3) the GNSS module's
  PPS pin wired to the XIAO and captured on RTC1 (µs-level UTC; a relay protocol change). If
  option 1 is kept, the lock limits above may need a look for its noise.

## 5. Node clock (node step 9, TS-3: starting values approved 2026-12-29)

For the node, to propose in SISMO_node. The beacon pairs are exact, so the node handoff §11
proposal stays, with smaller numbers:

- **Pairs:** `(t_node(N), t_recv(N))`, where `t_node` is the node's anchor converted to its TIMER2
  time.
- **Tie between LFXO and HFXO:** at each beacon the node captures TIMER2 on an app RTC0 compare
  event (DPPI). That gives an exact (RTC, TIMER2) pair; a line fit over recent pairs converts
  anchors to TIMER2 µs. The other way is to timestamp blocks on the RTC + TIMER pair, as the
  sample does. The node chooses.
- **Acquire:** after 3 beacons (3 s), fit offset and rate, then step. Allowed: the node is not
  recording.
- **Lock:** line fit over the last 16 pairs. Locked when the residuals stay under 20 µs RMS and the
  rate moves under 0.5 ppm over 8 beacons.
- **Track (and recording):** the same fit; corrections slewed only, capped at 20 ppm (handoff §11
  unchanged; µs corrections need far less).
- **Missed beacons:** holdover at the last rate. At 1 ppm of rate error, 60 s costs 60 µs. "Locked"
  clears after 60 s without a beacon. The holdover limit for the blocks is 5 min (under 1 ms at
  3 ppm), see the recording rules below. Both are set after measuring the crystal drift.
- `GET_TIME` `sync_state`: 0 none, 1 acquiring, 2 locked (handoff §11 already proposes this).

**Recording and the time base (decided by Denis, 2026-12-28; node changes, to propose in
SISMO_node):**

- **A session keeps the time base it started on, for every block, until it stops.** It never
  locks while recording.
- **Started unsynced** (node not locked): every block has `TIME_SYNCED` clear and is in µs since
  boot. Beacons that arrive during the session are **measured only**: the node keeps fitting its
  pairs but does not apply them (no acquire, no step, no switch to receiver time). So it is
  locked as soon as the session stops.
- **Starting unsynced needs a confirmation from the node's client:** `REC_START` and
  `REC_START_ALL` answer `NOT_SYNCED` when the node is not locked, unless the request sets
  `allow_unsynced` (section 6). The host warns ("not locked to the receiver clock") and asks the
  user before resending with the flag. That holds for every client, also SISMO_web over the PC's
  Bluetooth, where the node is never synced. A future `start_at_us` still needs a lock, flag or not.
- **Started synced:** tracks by slew only (≤ 20 ppm), never a step. `TIME_SYNCED` stays set in
  every block of the session, also in holdover, because the blocks stay on receiver time (the
  node converts at its last rate). Blocks begun after the holdover limit (starting value 5 min
  without a beacon) also get the new block flag **`SYNC_DEGRADED`** (log_format.md 3.2, bit 3):
  still receiver time, but its accuracy is no longer guaranteed. A log format change.
  Once set, `SYNC_DEGRADED` stays set for the rest of the session, even if beacons return,
  since the node only slews back and the error shrinks slowly (decided by Denis 2026-12-28).
- **A new receiver clock while recording is ignored** (decided by Denis 2026-12-28). After a
  receiver reboot its clock starts again from a new setting, and the receiver cannot know at
  once that a node records. Each beacon carries the receiver's `boot_id` (section 6). The node
  keeps the `boot_id` of the clock it locked to. While recording, beacons with another
  `boot_id` are measured only, like the beacons of an unsynced session: the session stays in
  holdover on its old clock, `SYNC_DEGRADED` follows after the holdover limit as usual, and the
  node acquires the new clock as soon as the session stops. Not recording: a new `boot_id`
  means drop the sync and acquire again, as a new `epoch` does.

## 6. Beacon (node protocol change, proposal TS-4)

`SYNC_BEACON` (0x50), request, no response (P-6 unchanged):

| Type | Field | Notes |
| --- | --- | --- |
| i64 | `central_time_us` | **D:** receiver UTC at the anchor of event `event_counter`. **B:** at queuing |
| u32 | `beacon_seq` | As now |
| u16 | `event_counter` | **New.** The connection event of this link whose anchor `central_time_us` gives (D) |
| u8 | `epoch` | **New** (the RP-5 proposal). Incremented at each step after beacons started; a new value means "drop your sync and acquire again" |
| u8 | `flags` | **New.** Bit 0 `time_source` is GPS (else host clock); bit 1 receiver holding; bit 7 queue-time stamp (B, `event_counter` unused). Bits 0–1 for the node log only |
| u32 | `boot_id` | **New** (decided 2026-12-28). Random, drawn by the receiver at each boot (hardware RNG); names the receiver clock the beacon comes from. A different value means a new clock (section 5) |

- The 12-byte form of today becomes 20 bytes. A node that sees the 12-byte form ignores it. The
  `protocol` version in `GET_VERSION` goes up, so the receiver knows which form to send.
- With B, `event_counter` is unused (sent as 0, flags bit 7 set): one format serves both.
- The 16-bit event counter wraps after 33 min at 30 ms. The node only matches it against its ring
  of the last few seconds, so a wrap does not matter.
- `boot_id` and `epoch` differ: `epoch` counts the steps of one receiver clock (one boot),
  `boot_id` tells one boot from another. A random 32-bit value repeats by chance about once in
  4 billion boots.

**`REC_START` (0x20) and `REC_START_ALL` (0x21) get a flags byte** (decided by Denis 2026-12-28,
section 5; node protocol change, to propose in SISMO_node with the beacon):

| Type | Field | Notes |
| --- | --- | --- |
| u32 | `session_id` | As now |
| u32 | `duration_s` | As now |
| char[12] | `name` | As now |
| u8 | `start_flags` | **New.** Bit 0 `allow_unsynced`: start even if the node is not locked. Other bits 0 |
| i64 | `start_at_us` | `REC_START_ALL` only, as now |

- Not locked and bit 0 clear: `NOT_SYNCED`, nothing started. The host warns and asks the user,
  then resends with bit 0 set.
- A future `start_at_us` needs a lock whatever bit 0 says (`NOT_SYNCED`).
- Locked: bit 0 makes no difference.
- A request in today's form (no `start_flags`) is read as bit 0 clear. The `protocol` version
  goes up with the beacon change, so the PC tool and SISMO_web know to send the new form.

## 7. Beacon schedule (TS-5, built 2026-12-29)

- One beacon a second to each ready node, staggered by 250 ms between slots, so they never pile up.
  Each uses the newest anchor of that link (at most one interval old).
- Write without response on Command, like today. 20 bytes, so the airtime cost is negligible
  (preview: 1.4 kB/s).
- During a download it goes on as usual. With D the interval change does not matter.
- The host may not send `SYNC_BEACON` (RP-5, `RELAY_REFUSED`), as already built.
- **Each node locks on its own** (decided by Denis 2026-12-28, `relay_protocol.md` RP-14): its
  own link, event counter and filter, onto the one receiver clock. The receiver reads every ready
  node's `GET_TIME` every 2 s and reports `sync_state` per node. `REC_START_ALL` to every node
  starts all or none: without `allow_unsynced`, it goes out only if a fresh read shows every ready
  node locked (`NOT_ALL_SYNCED` otherwise).

**As built (2026-12-29):**
- **Controller clock to the clock model** (`src/timesync/beacon.c`, `src/central/anchor.c`): anchor
  times come on the controller's RTC0, the clock model runs on the kernel's RTC1, the same
  32.768 kHz crystal. At start the receiver reads both counters in one tick for the low 24 bits of
  their difference D; the first anchor report gives the rest. Each anchor is stored on the local
  clock, per link, and dropped when the link goes.
- **Schedule** (`src/central/central.c`): a beacon of slot s goes out s × 250 ms past each whole
  second of uptime, from the moment the link is announced. It uses the link's newest anchor if it
  is at most 1 s old (`BC_MAX_AGE_US`), otherwise it is skipped and counted. It goes out only while
  the clock sends beacons (after the first lock, or the host clock; none after a step until locked
  again, option (b)). `beacon_seq` counts per link from 0; `boot_id` is drawn at each boot
  (`bt_rand`); flags bit 7 is clear (anchor beacon).
- **Log:** a link's beacons on or off, beacons sent and skipped in the status line; with
  `SISMO_ANCHOR_SPIKE_LOG`, each beacon.
- **Bench, DK node 1, PC clock as GPS through `R_SET_TIME`, about 4 min of beacons:** D was
  −11,028 ticks (−336.5 ms, as in the spike); beacons began 1 s after the lock; 255 sent,
  `beacon_seq` 0 to 254 with no gap, 0 skipped; anchor age 5.6 to 26.6 ms; slot 0 sent 0.2 to
  1.3 ms past the second. Beacon time against event number: 30,000.066 µs per event (the clock's
  +2.2 ppm rate), 13.7 µs rms off a line, 5.9 µs off a quadratic: the receiver clock's own loop
  steering, which every node follows alike. The node (SISMO_node `653312f`) takes only the 12-byte
  form, so it ignores these beacons until node step 9.
- Build: flash 253,500 B, RAM 95,092 B.

## 8. Measuring it (proposal TS-6, TS-7)

**The wire** (handoff R6), now used to measure the **end result**, not only the delay:

- **Sync error:** the XIAO and the DK each toggle a pin when their synced clocks reach each whole
  second. The DK captures the XIAO's edge with TIMER2 (GPIOTE → DPPI, as INT1) and logs the
  difference against its own toggle. That is the real error, everything included. Numbers: mean,
  RMS, worst case over 30 min, during a download, and in holdover with beacons stopped.
- **Delay, for comparison with B:** the XIAO toggles the pin when it queues a beacon; the DK
  captures it and logs it against the beacon's arrival.
- **Crystal drift** (receiver against node, and receiver against GPS): logged from the fits, over a
  drive or a few hours on the bench, to set the holdover limits.
- **On a scope**, as the Nordic sample: two pins (one per board) on two channels.

**TS-6 result (2026-12-30, node step 9d): 2.7 µs rms, worst 9.5 µs locked over 30 min.**
Method as approved by Denis 2026-12-30, changed from the first bullet above: only the XIAO
drives the pin. It cannot put an edge on a whole UTC second (its timers tick every 30.5 µs), so
it toggles XIAO D0 (P0.02) once a second at an exact RTC1 tick (a user compare channel → PPI →
GPIOTE, no software in the path) and logs the receiver UTC of that tick
(`src/timesync/sync_pulse.c`). The RTC1 counter equals the kernel tick count (checked at boot),
so the tick is on the base of `ts_local_us()`. The DK captures each edge on Arduino D3 (P1.05)
with TIMER2 CAPTURE[3] (GPIOTE → DPPI, as INT1) and logs its own UTC of it (SISMO_node
`src/timesync/pulse_in.c`). Error = node UTC − receiver UTC of the same edge, about 1 µs of
measurement resolution. Bench only: both built with `pulse.conf` (`CONFIG_SISMO_SYNC_PULSE`), wires
D0 → D3 and GND. Scripts: SISMO_node `tools/bench/bench_9d.py` and `wire_check.py`.

Bench: XIAO and DK node 1 (SISMO_node 9c, `07382d5` + the pulse input), PC clock as GPS, 44 min:

| Phase | Edges | Mean | rms | Worst | Notes |
| --- | --- | --- | --- | --- | --- |
| Track, locked | 1,801 | +0.99 µs | 2.73 µs | 9.5 µs | 30 min, locked at every edge |
| Downloads | 40 | +1.18 µs | 1.36 µs | 2.5 µs | 5 downloads of a 1.2 MB session, 7.8–8.6 s each (only 40 s) |
| Acquiring | 25 | −3.5 µs | 5.9 µs | 10.5 µs | Before the lock, the clock steps onto the fit |
| Holdover, no beacons | 301 | +8.6 µs | 29 µs | 56.5 µs | Node off the receiver's list for 5 min; "locked" cleared at 60 s |
| Relock | 78 | +1.0 µs | 12 µs | 58.5 µs | The worst edge is the holdover error before the acquire step; locked 18 s after reconnecting |

No edge lost on either side (0 late, 0 overrun). The +1 µs mean is about one TIMER2 step and the
same on every node, so it cancels between nodes. The holdover figure is an upper bound: the
receiver was still steered by the PC clock during it and moved up to about 145 µs from its
starting rate over the 5 min (from its own `PULSE` lines, `rx_rate.py`), so this run mixes the
receiver's loop with the node's own drift. To isolate the node's drift: a holdover run with the
GPS samples stopped too (both crystals free), done below. Against the RD-4 target (about 1 ms between
nodes) the locked error is about 100 times smaller, and 56 µs after 5 min supports the 5 min
`SYNC_DEGRADED` limit. Build (pulse image): flash 255,300 B, RAM 95,156 B. Not done: the
queue-delay comparison for method B (D is built), a scope check, a multi-hour drift run.

**Node holdover drift, both crystals free (2026-12-30): 9 µs after 5 min, 23 µs after 10 min.**
Same wire and images; `bench_9d.py --track 3 --hold 10 --downloads 0 --free-hold`: node 1 off
the receiver's list (no beacons) and no GPS samples, so the receiver free-runs on its crystal
at its last rate and the error is the node's held rate against the receiver crystal alone. The
receiver kept its clock usable without samples (all 601 holdover edges paired).

| Since the last beacon | 1 s | 51 s | 101 s | 201 s | 301 s | 401 s | 501 s | 601 s |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Error | −2 µs | 0 | 0 | +4 µs | +9 µs | +12 µs | +17 µs | +23 µs |

A straight line at 40 ns/s (0.040 ppm, the node's 16-beacon rate estimate against the truth),
0.84 µs scatter around it; the rate between the two crystals moved 0.028 ppm in the 10 min
(`hold_fit.py`). So the 56.5 µs of the run above came mostly from the receiver's own steering.
For the limits of section 5: about 1 µs at the 60 s "locked" timeout and 9 µs at the 5 min
`SYNC_DEGRADED` limit, about 25 times better than the 1 ppm assumed; the limits stay until a
long drift run with temperature changes (the car) is done. Same run, 3 min locked: 3.6 µs rms,
worst 11 µs; locked again 18 s after reconnecting.

**GPS without a ZUBoard on the bench** (TS-7): the backend is not ready. To test the GPS loop on the
bench, a test option in the PC tool could send the PC's clock as mode 1 samples, clearly named as a
test (for example `--fake-gps`). That bends the rule "the host never sends its own clock as GPS"
(section 7), so it needs Denis's OK. Without it, the loop is tested on `native_sim` only, and with
host-clock mode (2) on the bench.

## 9. Proposals to decide

| # | Proposal | Where |
| --- | --- | --- |
| TS-1 | **Decided 2026-12-29:** sync method D (anchor points), B as fallback. RD-4 amendment in SISMO_node | Both |
| TS-2 | Receiver GPS loop: model, lower envelope of 5, acquire 20 s, lock and track PI, slew 50 / 5 ppm. **Decided:** GPS quality gate in the receiver (RP-13) | Here |
| TS-3 | Node clock: pairs, LFXO–HFXO tie, acquire 3 beacons, lock fit of 16, holdover 60 s / 5 min. **Starting values approved by Denis 2026-12-29; tie built and measured in node step 9a (SISMO_node `5b8283f`): 0.34 µs rms 1 s ahead.** **Decided:** a session keeps its starting time base; unsynced: beacons measured only; synced past the holdover limit: `SYNC_DEGRADED` | Node |
| TS-4 | `SYNC_BEACON` 20 bytes: `event_counter`, `epoch`, `flags`, `boot_id`; protocol version up. **Decided:** `boot_id`, a new receiver clock ignored while recording; `REC_START` / `REC_START_ALL` `start_flags` bit 0 `allow_unsynced` | Node first |
| TS-5 | One beacon a second per node, staggered by 250 ms. **Built 2026-12-29** (below) | Here |
| TS-6 | Measure the end result with the wire. **Done 2026-12-30 (node step 9d): XIAO edge at an RTC1 tick, DK capture; locked 2.7 µs rms, worst 9.5 µs over 30 min** (section 8) | Both |
| TS-7 | `--fake-gps` test option in the PC tool, or not | Denis |
| TS-8 | Spike first, before building R6 | Both, see below |

**TS-8, spike before building:** about a day.
- **Receiver:** enable the anchor reports and log `(counter, anchor_us)` of the DK's link once a
  second, with no beacons yet.
- **Node** (SISMO_node, after its approval): enable the anchor reports on the net core, mirror the
  RTC, and log the same.
- **Check:** match the counters offline. The offset should be a straight line (the crystal
  difference) with µs scatter. If so, build D. If not (for example the anchor event does not cross
  the node's IPC), go back to B, designed in sections 1, 6 and 7.

**TS-8 result (2026-12-29): passed, D is built.** DK node 1 (SISMO_node, spike image) and the
XIAO, both built with `spike_anchor.conf` (`CONFIG_SISMO_ANCHOR_SPIKE_LOG=y`), 30 ms interval,
one event in 32 logged on each side, 296 s.

| Check | Result |
| --- | --- |
| Events matched by counter | 305 (11136 to 20992); a few reports missing on each side, as expected (a report needs a packet received) |
| Receiver anchor minus node anchor, residual from a line | rms 0.64 µs, worst 1.66 µs, 99 % within 1.45 µs: the 1 µs resolution of the reports |
| Rate between the two 32 kHz crystals | 19.52 ppm (both set for 50 ppm), within ±0.02 ppm in every 30 s window |
| Curvature over 5 min | none to speak of: a quadratic fit lowers the rms only from 0.64 to 0.59 µs |
| 32 events apart | exactly 960,000 µs on the receiver (it schedules them); 959,979–959,983 µs on the node |
| Node RTC0 mirror minus anchor, read when the report is handled | 558 µs to 2.7 ms, never negative: the IPC channel 4 clear works |
| Receiver `ts_local_us()` at the report minus anchor | −336.3 to −333.9 ms: a fixed offset (RTC0 and RTC1 start at different times) plus 0 to 2.5 ms of handling time; no drift, both clocks are the same crystal |

The code stays: `src/central/anchor.{h,c}` here and `src/timesync/anchor.{h,c}` in SISMO_node,
with the log option off by default. Not covered by the spike, still a risk for node step 9: the
tie between the node's mirror (LFXO) and TIMER2 (HFXO), clocks.md §6 (a). A node's filter must
follow a rate error of about 20 ppm; each node's crystal is its own.

Every number above is a starting value, measured in R6 before it is fixed.
