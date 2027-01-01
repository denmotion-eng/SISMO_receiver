# Handoff — SISMO receiver firmware (XIAO nRF52840)

**Status: approved by Denis (2026-12-23). R1 done (`bbff55e`); R2 done, relay protocol
approved v1 (`docs/relay_protocol.md`); R3 done (BLE central, one node); R4 done (USB
relay, one node); R5 done on one DK (several nodes; 4 at once still to test); R6 done
on one DK with node step 9 (time sync: 2.7 µs rms between receiver and node, measured
with a wire; real GPS and 4 nodes still to test); R7 done on one DK (scheduled start
all; 4 nodes still to test); R8 done on one DK with node step 10a (bonding; relay
protocol 4; 4 nodes still to test); node step 10b-3 (firmware update through the
receiver) done on one DK, see after R8.
Node step 10b (MCUboot and signed updates, app and network core) is done.
SISMO_web uses the receiver (2027-01-01): nodes through it, and its clock set from the host
clock only (decided by Denis: the R6 loop never locked on real GPS through NAV-PVT, see
`docs/timesync.md` section 4 and SISMO_web `docs/receiver-clock/gps-vs-pc-clock.md`; GPS
options to check with the 4 nodes and the ZUBoard).
Next: to be set by Denis.**

Handoff for Claude Code in VS Code. Read this file fully before writing any code.
Companion repo: `C:\git\SISMO_node` (node firmware, steps 1–8 done). The node's
protocol (`docs/protocol.md`), review decisions RD-1 to RD-7
(`docs/review_2026-12-20.md`) and handoff are the reference for everything the
receiver talks to.
Living spec (French, source of truth for decisions): "Spec — Plateforme ZUBoard :
Vibrations (Phase 1) et Sonar (Phase 2)", https://claude.ai/artifact/FpecySwMNStNasRP8cnCbr,
section "Étape B — 4 capteurs sans fil".

## 1. Context

SISMO measures vibrations on a Hyundai Ioniq 5 to find which wheel is out of
balance. Four sensor nodes (nRF5340), one near each wheel, record full-rate
accelerometer data to flash and send a live preview over Bluetooth LE.

The **receiver** is a Seeed XIAO nRF52840 plugged into the ZUBoard over USB-C.
It is the BLE central of the 4 nodes and the bridge between them and the
ZUBoard (SISMO_web backend, repo `C:\git\SISMO_web`) or a PC.

It is needed now for node step 9 (time sync): the node handoff says time sync
starts "only after a central exists". So far the node was tested with the
Windows PC as central (`tools/sismo_dl.py --ble`).

## 2. Hardware

| Item | Choice | Notes |
| --- | --- | --- |
| Board | Seeed XIAO nRF52840 (DigiKey 1597-102010448-ND, not the Sense) | Zephyr board `xiao_ble` (NCS v3.4.3, `zephyr/boards/seeed/xiao_ble`). nRF52840: Cortex-M4F 64 MHz, 1 MB flash, 256 KB RAM, native USB. |
| Onboard | RGB LED (`led0` red, `led1` green, `led2` blue), 2 MB QSPI flash (P25Q16H), reset button only (no user button) | |
| Bootloader | Adafruit nRF52 UF2 bootloader with SoftDevice S140 v7, as shipped by Seeed | Board flash layout: application from 0x27000 (788 KB), settings 32 KB at 0xEC000, bootloader at 0xF4000. The build makes `zephyr.uf2`. |
| Flashing | **UF2 by Denis:** double-tap reset, a USB drive appears, copy `build/.../zephyr.uf2` onto it | No onboard debugger. SWD through the DK's Debug out is possible later, but a full chip erase would wipe the UF2 bootloader. |
| Link to host | USB-C to the ZUBoard (or the PC on the bench) | Enumerates today as COM8, VID 0x2886 / PID 0x8045 (Seeed factory firmware). |
| Power | From USB | No battery. |

## 3. Requirements

| Area | Requirement |
| --- | --- |
| BLE central | Connect to up to **4 SISMO nodes** at once. Find them by the SISMO service UUID (`60160001-02fa-4f83-9fde-2e1481c4853a`) and their name `SISMO-<node_id>`. 2M PHY, data length 251, ATT MTU 498 (frames up to 495 bytes, as the node offers). Reconnect on its own after a link loss. |
| Node protocol | Speak the node protocol as it is (`SISMO_node/docs/protocol.md`): requests on Command, responses on Response, events on Preview and Bulk. The receiver does not change the node protocol; a needed change is proposed in SISMO_node first. |
| USB to host | USB CDC-ACM serial port, frames COBS-encoded with a 0x00 delimiter, as on the node. A one-byte envelope tells which node a frame is for or from (`node_id`, 0x00 the receiver, 0xFF every node), plus receiver-own commands (status, scan, node list, time, reboot, UF2 bootloader). Approved v1: `docs/relay_protocol.md`. A second CDC-ACM port carries the text log. The relay port uses the node's CDC-ACM class copy (`sismo_cdc_acm.c`). |
| Live preview | Forward every `PREVIEW_*` event from every node to the host, with the node it came from. About 1.5 kB/s per node, 6 kB/s for 4. |
| Download | Bulk download of a session from one node through the receiver (node measured 131–142 kB/s over BLE to a PC). Downloads go one node at a time; USB straight to the node stays the fast path (635–663 kB/s). |
| Time | The receiver keeps the central clock for `SYNC_BEACON` (RD-4), in UTC µs, set by the ZUBoard from GPS (first setting once GPS has a valid time; the system clock is never passed off as GPS). It is tuned like a PLL before recording (acquire, lock, track), takes only slew once beacons run, and holds its rate, ignoring GPS, while any node records or when GPS is lost (`docs/relay_protocol.md` section 7, RP-5). Without GPS, a labelled host-clock mode, bench and field (RP-9). Loss of lock and GPS loss defined (RP-10); the offset from GPS stays measured while holding, for the session log (RP-11). Thresholds set in R6. |
| Time sync | Send `SYNC_BEACON` to each connected node (RD-4: about 1 ms between nodes after the node's filter; the node slews, never steps, RD-4 amendment). Measure the real GATT delay (node step 9). |
| Start all | Send `REC_START_ALL` with the same session ID and a common future `start_at_us` to every connected node (protocol P-1). |
| Security (later) | Bond with the nodes when node step 10 adds bonding with an accept list (RD-6). |
| Coding | Same as the node: BARR-C style plus a MISRA-inspired subset, fixed-width types, no dynamic allocation after init, every return code checked, pins in devicetree only. |
| Tests | Zephyr ztest on `native_sim` for everything not tied to the radio or USB (envelope parser, COBS, beacon scheduling, node table). |

## 4. Software stack and conventions

- nRF Connect SDK **v3.4.3**, same as the node; board `xiao_ble`. The
  nRF52840 has one core, so no sysbuild network-core image (sysbuild may
  still be used for consistency).
- Logging: the XIAO has no UART debugger, so the log goes over USB too, on a
  second CDC-ACM port, as text (RP-7).
- Reuse from SISMO_node where it fits: frame CRC (CRC-16/CCITT-FALSE), COBS,
  the PC tool (`tools/sismo_dl.py` gets a mode that goes through the
  receiver). Copied code keeps a note of where it came from; shared code is
  not split into a library before both repos need it.
- Keep the PC tool in SISMO_node or move it to a shared place: open (§7).

Suggested layout:

```
SISMO_receiver/
  CMakeLists.txt  prj.conf  Kconfig
  boards/xiao_ble.overlay
  src/
    main.c
    central/       # scan, connect, GATT discovery, subscriptions, reconnect
    relay/         # USB CDC-ACM, COBS, envelope, routing to and from nodes
    timesync/      # central clock, beacon schedule, GATT delay measurement
  tests/           # ztest suites for native_sim
  docs/handoff.md  docs/relay_protocol.md
  README.md
```

## 5. Plan (in order, one step at a time; stop and report after each)

Steps are numbered R1… so they are not confused with the node's steps.

1. **R1 — Toolchain and skeleton.** Build a minimal app for `xiao_ble`
   (NCS v3.4.3), producing `zephyr.uf2`. Log over USB CDC-ACM, LED
   heartbeat. Host test suite on `native_sim`. Denis flashes it over UF2.
   Done when it enumerates, logs, and a host test passes. Record the RAM and
   flash used.
2. **R2 — Relay protocol design.** Write `docs/relay_protocol.md`: the USB
   envelope (node slot or address, direction, receiver-own commands and
   status codes), how preview events are tagged with their node, how a
   download is routed, how the host sets the receiver clock. Show it to Denis
   before implementing.
3. **R3 — BLE central, one node.** Scan, connect to the DK node, 2M PHY, data
   length, MTU 498, discover the service, subscribe to Response, Preview and
   Bulk, send `GET_VERSION` and print the answer. Reconnect after a node reset.
   Report the connection interval, PHY and MTU actually obtained.
   **Measured (2026-12-23, DK node at about 1 m):** 2M PHY both ways, data
   length 251 B, ATT MTU 498, connection interval 30 ms (15–30 ms offered;
   the node's own 15–30 ms request keeps it at 30 ms). Found to ready in
   about 1.1 s, `GET_VERSION` 60 ms later. After a node power cycle: loss
   seen at the 4 s supervision timeout, ready again 1.2 s later. FFT preview
   1.40 kB/s (4.8 events/s), 0 lost in 1,023 events. RSSI −38 to −46 dBm.
   Build: flash 212,384 B, RAM 57,660 B. The receiver asks for 2M PHY only
   if the ready link is not on it (both sides asking collided: HCI 0x3A).
4. **R4 — USB relay, host-tested parser.** The envelope parser and COBS on
   `native_sim`, then commands from the PC through the receiver to the node,
   preview events forwarded, a bulk download through the receiver.
   `sismo_dl.py` gets a mode for it. The relay port uses the node's CDC-ACM
   class copy (`sismo_cdc_acm.c`); the log moves to a second port. Check
   `R_ENTER_UF2` on the board. Measure the preview loss, the USB rate and
   the download rate through the receiver.
   **Measured (2026-12-23, DK node 1, PC tool `--receiver`, SISMO_node
   `c95dd6b`):** relay on interface 0, log on interface 2, as RP-7. Node
   commands pass unchanged (`info`, `list`, `status`). Preview 60 s: 289
   events, 0 lost, 1,410 B/s, none dropped in the receiver. Download of a
   1.2 MB session (293 blocks): 143 kB/s, every block good, no re-reads,
   so no slower than the PC straight over BLE (131–142 kB/s); BLE is the
   limit (the node took a 15 ms interval during it). USB carried that with
   0 bulk events dropped; its own ceiling is not measured (nothing on the
   board sends faster). `NO_NODE`, `RELAY_REFUSED` to 0xFF and
   `R_ENTER_UF2` (GPREGRET 0x57, the UF2 drive appears) checked on the
   board. Build: flash 222,056 B, RAM 82,692 B. Implemented now:
   `R_GET_VERSION`, `R_GET_STATUS`, `R_REBOOT`, `R_ENTER_UF2`; `R_SCAN`,
   the node list and the clock answer `UNSUPPORTED` until R5 and R6;
   `R_GET_STATUS` gives the advertising RSSI and wheel 0 until R5. One
   difference from section 4.1: a host request with the same `(id, seq)`
   as the receiver's own `GET_VERSION` gets `RELAY_FULL` instead of being
   held (only possible right after connecting). The class copy's two ring
   buffers clashed with Zephyr's class (log port) at link time; renamed in
   SISMO_node (`995a658`, approved), and the receiver's copy is again
   unchanged from it.
5. **R5 — Several nodes.** Up to 4 connections, a node table (slot, node ID,
   wheel, link state), connection intervals chosen so 4 previews and one
   download fit. With one DK, test reconnects and the table; test 4 nodes
   when they exist (or with fake peripherals on spare boards).
   **Done (2026-12-24, DK node 1):** up to 4 links (`BT_MAX_CONN` 4), set
   up one at a time (the GATT Discovery Manager is single-instance). Node
   table and policy in `src/central/node_table.c` (host-tested). After a
   link is ready the receiver sends `GET_VERSION` then `GET_IDENTITY` (the
   wheel), then announces it (`R_NODE_STATE`); a log warning if the wheel is
   unset or another ready node has the same wheel. Node list in settings
   (NVS, `sismo/nodes`); a node taken off the list is disconnected at once.
   The receiver scans on its own while a slot is free and a listed node is
   missing (fast with no link, else 30 ms every 320 ms), paused during a
   download and during a link set-up. `R_SCAN` sees only nodes not
   connected: the node takes one connection and stops advertising while
   held. Intervals: 15–30 ms; during a download the other links go to
   60 ms and only those are restored after it (restoring the download node
   too collided with its own request, HCI 0x3A). Before `R_REBOOT` and
   `R_ENTER_UF2` the receiver closes its links (reason 0x15), so the nodes
   advertise again at once. Link RSSI read live (`BT_CTLR_CONN_RSSI`).
   `sismo_dl.py receiver` gets `--scan`, `--nodes`, `--set-nodes` (SISMO_node
   `4b7a5e8`).
   **Measured:** list set to `[2]`: node 1 dropped and stayed out; list
   emptied: node 1 ready 1.43 s later; list kept across `R_REBOOT`. After a
   node reset: ready 1.47 s after the loss (seen at the 4 s supervision
   timeout); after a receiver reboot: ready 1.44 s after boot (4.5 s before
   closing the links first). Download of a 1.2 MB session: 132–135 kB/s
   (3 runs, all blocks good); a test image with `BT_MAX_CONN` 1 gave
   137 kB/s, so 4 links cost 2–4%; the rest of the gap to R4's 143 kB/s is
   there with one link too (bench, not checked). Preview 60 s: 292 events,
   0 lost, 1,411 B/s. Build: flash 244,640 B, RAM 94,004 B. Not tested:
   4 nodes at once, duplicate node IDs, duplicate wheels (need more nodes).
6. **R6 — Time sync, with node step 9.** Central clock set from GPS through
   the host and tuned like a PLL (acquire, lock, track; held while a node
   records; `docs/relay_protocol.md` section 7). Design the beacon period,
   filter, thresholds and slew limits with the node (node handoff §11 numbers
   as starting values), and the "drop your sync" signal after a step (node
   protocol change, proposed in SISMO_node first). `SYNC_BEACON` sent to each
   node; measure the real GATT delay. Proposed
   measurement on the bench: a wire from a XIAO pin to a DK pin; the XIAO
   toggles it when it queues a beacon, and the DK time-stamps the edge with
   its hardware timer (GPIOTE → DPPI → TIMER, as for INT1) and compares it
   with the beacon's arrival. Together with node step 9: the node's filter,
   the slew, behaviour when beacons are missed (node handoff §11).
   **Done (2026-12-30, DK node 1, with SISMO_node step 9; design and results
   in `docs/timesync.md`, decisions TS-1 to TS-8):**
   - **Receiver clock** (`src/timesync/rclock.c`, host-tested): set by
     `R_SET_TIME` (GPS samples with their quality, RP-13), acquire, lock and
     track as a PLL, held while a node records (polled with `REC_STATUS` and
     `GET_TIME`, RP-14); host-clock mode without GPS (RP-9).
   - **Sync method D instead of queue-time beacons** (TS-1, decided after the
     TS-8 spike): both radios see each connection event's anchor point at the
     same instant, so a beacon says "event N was at receiver UTC T" and the
     GATT delay drops out. The receiver keeps each link's anchor reports on
     its clock (`src/central/anchor.c`). The wire was used for the end result
     instead of the delay.
   - **`SYNC_BEACON`**, 20 bytes (node protocol 2, proposed and built in
     SISMO_node): one a second per ready node, staggered 250 ms by slot
     (TS-5), with `epoch` (a step: drop your sync) and `boot_id` (a new
     receiver clock); none after a step until locked again.
   - **Node side** (SISMO_node 9a–9c): the LFXO–HFXO tie, beacon pairs, and
     the node clock (acquire, lock with hysteresis, track by slew, holdover,
     `NOT_SYNCED` starts, `SYNC_DEGRADED`).
   **Measured:** beacons with no gap and none skipped, the anchor 5.6 to
   26.6 ms old when sent; a beacon reaches the node about 31 ms after its
   event, which D makes irrelevant. Receiver locked 75 s after the PC clock
   set it; the node locked 19–26 s after its first beacon. **Wire (TS-6):**
   the XIAO toggles D0 at an exact RTC1 tick (`src/timesync/sync_pulse.c`,
   bench option `pulse.conf`), the DK captures it on D3 with its sample
   timer; node UTC minus receiver UTC of each edge: locked 30 min 2.73 µs
   rms, worst 9.5 µs; during downloads 1.36 µs rms; no beacons with both
   crystals free 9 µs after 5 min and 23 µs after 10 min (0.040 ppm). The
   RD-4 target is about 1 ms between nodes. Build: flash 253,500 B, RAM
   95,092 B.
   **Not tested or not built:** real GPS from the ZUBoard (the bench sends the
   PC clock as GPS samples from test scripts, SISMO_node `tools/bench/`; the
   `--fake-gps` PC tool option, TS-7, is still open); 4 nodes at once;
   crystal drift over hours and with temperature (the holdover limits stay
   60 s and 5 min); `REC_START_ALL` to 0xFF only when every node is locked
   (`NOT_ALL_SYNCED`, RP-14, designed, not built: with R7). SISMO_web must
   send `allow_unsynced` to start a node that is not locked.
7. **R7 — Start all.** `REC_START_ALL` with a common future start time to
   every connected node; check on the logs downloaded afterwards that the
   nodes started within the sync target.
   **Done (2026-12-30, DK node 1, with SISMO_node; design approved by Denis
   the same day):**
   - **Node** (SISMO_node, `protocol.md` 5.2, same protocol 2): a future
     `start_at_us` needs the lock, a non-zero session ID and 10 ms to 60 s
     of lead, else `NOT_SYNCED` or `BAD_PARAM`. The session is created at
     once (`start_us` = `start_at_us`), `REC_STATUS` says 2 (waiting), and
     the recorder drops the samples timed before `start_at_us`, so the first
     stored sample is the first at or after it. `duration_s` counts from
     `start_at_us`. `REC_STOP` while waiting cancels and erases the empty
     session; its ID stays used (the index never reuses IDs).
   - **Receiver** (RP-14, built): `REC_START_ALL` to 0xFF reads `GET_TIME`
     from every ready node at once and sends the start only if all are
     locked, else `NOT_ALL_SYNCED` for each (no answer within 500 ms counts
     as not locked); skipped with `allow_unsynced`. A start under 200 ms
     ahead of the receiver clock is refused, `BAD_PARAM` for each node, and
     again after the check if less than 50 ms is left (so no node is left
     near its 10 ms minimum, some starting and some refusing).
   - **Start result** (RP-15, relay protocol 3, decided by Denis 2026-12-30):
     after each `REC_START_ALL` to 0xFF the receiver sends `R_START_RESULT`
     with every node's answer and an outcome (all started, none, split,
     incomplete), and keeps the last one in `R_GET_STATUS`, so SISMO_web can
     show a split start. While the receiver clock is not set, the start is
     refused with `NO_CLOCK` (a node may still hold a lock from an earlier
     receiver boot), except a start now with `allow_unsynced` (RP-12).
     A listed node that is not connected does not block the start (decided
     by Denis 2026-12-30): SISMO_web alerts the user about it.
   - **PC tool:** `sismo_dl.py --receiver start --all --id N --in S`;
     bench script `tools/bench/bench_r7.py` (SISMO_node).
   **Measured (bench_r7.py, PC clock as GPS, all checks passed):** before
   the lock, `NOT_ALL_SYNCED` (check 64 ms round trip from the PC); the lock
   check took 31–111 ms in the receiver; a start 2 s ahead: waiting, then
   recording at `start_at_us`, closed by its 5 s duration; first block
   `t0_us` 195, 204 and 27 µs after `start_at_us` (three runs) (one period 312.5 µs nominal),
   `TIME_SYNCED`, no gap; session `start_us` equal to `start_at_us`.
   Cancel while waiting: 0 blocks, session gone. Refusals: 100 ms ahead
   (receiver), 61 s ahead and ID 0 (node). Every start-all got its
   `R_START_RESULT` (outcome 0 when accepted, 1 when refused); right after a
   receiver reboot, with the node still locked from before, `NO_CLOCK`.
   A split start is host-tested only (it needs two nodes). The duration ends about 35 ms
   late (from a 5 s and a 3 s session: 16,733 and 10,086 samples, so
   3,324 Hz; estimate). Build: receiver flash 256,540 B, RAM 95,348 B; node
   app flash 378,112 B, RAM 307,712 B. Host tests: receiver 92, node 104,
   PC tool 24.
   **Not tested:** 4 nodes started together (the start spread between nodes
   is what R7 is for: needs more nodes); real GPS.
8. **R8 — Bonding, with node step 10a (RD-6).** LE Secure Connections bonding;
   the receiver keeps its bonds in settings. Measure the reconnect time.
   **Decided by Denis (2026-12-30):** the receiver and the bench PC bond with each
   node (up to 3 bonds on a node); a node's pairing window opens by USB command
   (120 s) or for 5 min after power-up while it has no bond; one connection per
   node; node step 10 split, bonding (10a) now with R8, MCUboot and DFU (10b) later.
   **Design approved by Denis (2026-12-30)** (SISMO_node `docs/security.md`, node
   protocol 3 and relay protocol 4).
   **Done (2026-12-30, DK node 1 with SISMO_node step 10a, `786576a`):**
   - **Link set-up** (`src/central/central.c`): security level 2 first, then MTU,
     data length, discovery and subscriptions as before. A bonded node encrypts with
     the stored key; a new one pairs (LE Secure Connections, Just Works). Bonds in
     settings (`CONFIG_BT_MAX_PAIRED` 8), loaded after `bt_enable()`; subscriptions
     volatile, so they end with the link as before. With security first, the node's
     own MTU exchange is over when the receiver asks (`-EALREADY`): the receiver then
     goes straight to discovery.
   - **Policy** (`src/central/pair_policy.c`, host-tested): a refusal or a link that
     never establishes (0x3E: the node's accept list filters the receiver out) backs
     that address off for 60 s; key missing deletes the receiver's bond and pairs
     again at the next connection; a link lost after encryption is an ordinary loss.
     The node ID last seen at each bonded address is kept in settings
     (`sismo/bondids`) for `R_GET_BONDS`.
   - **Relay protocol 4** (`docs/relay_protocol.md` 5, 5.1 and 6.1): `R_NODE_STATE`
     8 bytes (`security`, `pair_error`; also sent when a set-up ends with a pairing
     error), `security` in the `R_GET_STATUS` node entries (27 bytes) and the refused
     list after the last start-all, `R_GET_BONDS` (0x87), `R_UNPAIR` (0x88). The
     receiver's `proto_defs.h` copy is node protocol 3.
   - **PC tool** (SISMO_node `tools/sismo_dl.py`): `receiver --bonds`,
     `--unpair ADDR [--type]`, `--unpair-all`; the status and `R_NODE_STATE` print the
     security, the pairing error and the refused nodes; relay protocol 1 to 4 parsed.
   - Fixed on the way: the "ATT MTU 0 (max frame 4294967293)" log after a failed
     exchange.
   **Measured (bench, DK about 1 m):**
   - First pairing (node window open): connection to encrypted and bonded 0.52 s,
     connection to ready 1.71 s; the node's window closed after the bond.
   - Bonded reconnect: after a receiver reboot (UF2 update kept the bond), ready
     1.52 s after boot (R5 1.44 s); after a node reset, 1.81–2.12 s from the loss to
     ready (3 runs; R5 1.47 s). Encryption takes 181 ms of it each time.
   - Refusals: with the node's window closed and no bond for the receiver, the link
     ends with 0x3E, `pair_error` 0xFE, retried exactly 60 s later. Node `unpair` of
     the receiver, then window open: at the next try "key missing" (2), the receiver
     deleted its bond and paired again in 0.52 s. `R_UNPAIR` on the receiver: the node
     (window closed) refuses the new pairing, seen as error 9; it pairs again once the
     node's window opens. `R_UNPAIR` of an unknown address: `NOT_FOUND`.
   - Download of the 1.2 MB session through the receiver, encrypted: 143 kB/s (3 runs,
     all blocks good; R5 132–135 kB/s). Preview 60 s: 311 events, 0 lost, 1,396 B/s
     (raw mode).
   - Wire (TS-6 set-up, bench images with `pulse.conf`, shortened run): sync is
     unchanged by encryption. Locked 3 min 3.87 µs rms, worst 9.25 µs (R6: 30 min
     2.73 µs rms, worst 9.5 µs); during a download 1.39 µs rms (R6 1.36); 30 s holdover
     within 5.3 µs.
   - The PC over BLE (node 10a): pairs in a window, reconnects bonded; Windows uses
     its public address (`F0:68:E3:6E:51:A7`), no resolvable address to resolve.
   - Build: flash 302,496 B (+45,956 against R7's 256,540), RAM 103,512 B (+8,164).
     Host tests 109 (was 92); PC tool 29 (was 26).
   **Not tested:** 4 nodes, each with its own bond; the receiver's bond table full
   (8); a node at protocol 2 (no SMP) no longer gets past the set-up (refused, backs
   off).

   **With node step 10b-3 (2026-12-31, DK node 1; SISMO_node `docs/dfu.md`):** firmware
   updates of a node through the receiver (node protocol 4, `DFU_SMP` carries MCUmgr SMP).
   - Node requests up to 495 bytes (`RELAY_REQ_MAX`, was 64; the node's Command
     characteristic now takes 495). `R_GET_VERSION` reports a 496-byte envelope; relay
     protocol still 4 (the limit was already reported there). `central_send()` refuses a
     frame over the link's ATT MTU − 3 (`RELAY_REFUSED`). `DFU_SMP` and `ENTER_DFU` to
     every node are refused (not in the 0xFF list). The `proto_defs.h` copy is node
     protocol 4; a node in DFU mode (`REC_STATUS` state 4) does not count as recording.
   - **Measured** (`sismo_dl.py --receiver dfu`, 426 KB app): upload 62.1–62.3 s
     (6.8–6.9 kB/s, one chunk per round trip at 30 ms), node back 17.8 s after the reset,
     no link loss during the upload. Once 77.9 s: one connection attempt after the reset
     failed to establish (0x3E) and the R8 policy backed off 60 s. On the board: 495 bytes
     pass, 496 refused, `ENTER_DFU` to 0xFF refused. Build: flash 302,612 B (+116),
     RAM 103,896 B (+384). Host tests 109 (more checks in two cases).
   - Then the node asks for 7.5–15 ms while in DFU mode over BLE (decided by Denis): the
     receiver gives 15 ms, upload 35.3 s (12.1 kB/s), back 17.8 s. The receiver does not slow
     its other links during an update as it does during a download (to look at with 4 nodes).

## 6. Rules for working on this repo

- Change code only when asked; propose design choices and wait for approval on
  anything listed as open below.
- Never hard-code pins: devicetree only.
- Measure, don't assume: report real numbers (RAM and flash from the build,
  throughput, loss, GATT delay).
- Keep the spec in sync: at the end of each step, summarize what changed so
  Denis can update the spec.
- A change to the node protocol is proposed in SISMO_node, not made here.

## 7. Open questions (do not decide alone)

Closed 2026-12-23 by the relay protocol decisions (`docs/relay_protocol.md`
section 10): USB envelope and receiver commands (RP-1 to RP-3, RP-6),
`PREVIEW_FFT` to `spectrum` in the SISMO_web backend (RP-8), node list in
settings (RP-4), time base from GPS through the ZUBoard (RP-5), log on a
second USB port (RP-7), clock without GPS, loss of lock and offset logging
(RP-9 to RP-11), recording without any clock (RP-12).

Still open:

- Where the PC tool lives once two repos use it (stay in SISMO_node, or a
  shared tools repo).
- USB VID/PID for production (deferred, same as the node).
