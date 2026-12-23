# Relay protocol (draft v1)

Status: **draft for Denis's review** (step R2, 2026-12-23). Nothing here is implemented yet.
Proposals that need a decision are marked **RP-n** and listed in section 10.

This is the protocol between the host (the SISMO_web backend on the ZUBoard, or the PC tool) and
the receiver, over the receiver's USB serial port. It carries the node protocol
(`SISMO_node/docs/protocol.md`, approved v1) unchanged, adding only the node each frame is for or
from, plus a few commands for the receiver itself.

## 1. Principles

- **Node frames pass through byte for byte.** A node request, response or event keeps its `len`,
  `id`, `seq`, `status`, payload and CRC. The receiver never edits a node frame, so the host
  parses node frames with the code it already has (`sismo_dl.py`), and the node protocol stays
  the only definition of the node commands.
- **One extra byte: the address.** The envelope is one address byte followed by one frame.
- **The receiver's own commands use the node protocol's frame format** (same `len`, `seq`,
  `status`, CRC-16/CCITT-FALSE), addressed to the receiver. One parser for everything.
- **Same USB framing as the node:** COBS, a 0x00 after each frame and a 0x00 before it (protocol
  3.1, P-5). The host and the receiver resync at the next 0x00.
- **The direction tells requests from responses**, as in the node protocol. Host to receiver:
  requests. Receiver to host: responses and events.
- **The receiver stays a plain relay.** It does not turn `PREVIEW_FFT` into SISMO_web `spectrum`
  messages; the backend does (RP-8). The receiver adds the things only a central can do:
  scanning, connecting, the time beacon, and fanning one request out to every node.

## 2. Frame on the USB line

```
on the wire:   00 | COBS( envelope ) | 00
envelope:      | addr u8 | frame |
frame:         | len u16 | id u8 | seq u8 | [status u8] | payload | crc16 u16 |   (protocol.md 2)
```

- `frame` is exactly a node protocol frame: a request from the host, a response or an event from
  the receiver. Its `crc16` covers the frame only, not `addr`.
- The envelope's length is `1 + frame.len`; a decoded envelope whose length does not match is
  dropped.
- `addr` is not covered by a CRC, and needs none (RP-2): USB checks every packet with its own CRC
  and retries, so bytes arrive unchanged or not at all. A lost byte, in `addr` or anywhere else,
  changes the envelope length, which no longer matches `len`, and the frame is dropped. A bad
  frame is **dropped without a reply**, as on the node (protocol.md 2); the host retries after its
  timeout.

### 2.1 Addresses

| `addr` | Meaning |
| --- | --- |
| 0x00 | The receiver itself (section 5) |
| 0x01–0xFE | The node with that `node_id` (protocol `SET_IDENTITY`, advertised as `SISMO-<node_id>`) |
| 0xFF | Every connected node (host to receiver only; section 4.3) |

Nodes are addressed by `node_id`, not by connection slot (**RP-1**):

- it is what the host knows (wheel mapping, session files), and it does not change when a node
  reconnects into another slot, so a retried command never reaches the wrong node;
- a node still at `node_id` 0 (advertising `SISMO`) cannot be addressed and is not connected
  (section 6); set its ID first over USB or with the PC over BLE.

### 2.2 Sizes

| Direction | Largest frame | Largest envelope | Why |
| --- | --- | --- | --- |
| Host to the receiver (any `addr`) | 64 | 65 | The node's Command characteristic takes requests up to 64 bytes; receiver requests are shorter |
| Node to host | 495 | 496 | ATT MTU 498 − 3 (the node sizes its events to the MTU) |
| Receiver to host | 512 | 513 | Receiver responses and events (section 5) |

- A node request longer than 64 bytes is answered `RELAY_REFUSED` (section 3).
- The receiver's input buffer holds 520 bytes; a longer envelope cannot be read whole and is
  dropped without a reply.
- COBS adds at most 1 byte per 254, plus the two 0x00.

## 3. Status codes

Responses from the receiver use the node's status codes (protocol.md 4) where the meaning is the
same, and add codes from 0x20 for things only the relay can report. The node never sends 0x20 or
higher, so the host can always tell who answered.

| Code | Name | Sent for | Meaning |
| --- | --- | --- | --- |
| 0x00–0x0F | (protocol.md 4) | Receiver commands | Same meaning as on the node: `OK`, `UNKNOWN_CMD`, `BAD_LENGTH`, `BAD_PARAM`, `BUSY`, `INTERNAL`… |
| 0x20 | `NO_NODE` | A node address | No connected node has this `node_id` |
| 0x21 | `NODE_LOST` | A node address | The link dropped after the request was sent and before the response came |
| 0x22 | `RELAY_FULL` | A node address | No room to queue the request for that node; retry later |
| 0x23 | `RELAY_REFUSED` | A node address | The host may not send this through the receiver: `SYNC_BEACON` (the receiver is the only beacon source, section 7), or a request over 64 bytes |
| 0x24 | `DOWNLOAD_ACTIVE` | A node address | `SESS_READ` while another node is downloading through the receiver (section 4.4) |

A response the receiver makes on a node's behalf carries that node's `addr` and the request's `id`
and `seq`, and no payload. **Every request gets exactly one response**, from the node or from the
receiver, except `SYNC_BEACON`, which has none on the node either.

## 4. Talking to the nodes

### 4.1 Requests and responses

1. The host sends `addr = node_id` and a node request, with its own `seq`.
2. The receiver checks the frame (length, CRC), refuses what section 3 lists, and writes the frame
   unchanged to that node's Command characteristic (write without response).
3. The node's response, from the Response characteristic, goes to the host with the same `addr`.

- **Retries stay safe.** The node remembers `(id, seq)` per transport for 5 s (protocol.md 2); the
  receiver forwards a retry unchanged, so the node answers it from its copy.
- **The receiver's own requests to a node** are read-only: `GET_VERSION` and `GET_IDENTITY` after
  connecting, `GET_TIME` for sync checks, and `SYNC_BEACON` (no response). The receiver keeps
  the `(id, seq)` of every request in flight per node, its own and the host's; a response that
  matches one of its own is used by the receiver and not forwarded. Two requests in flight to the
  same node never share an `(id, seq)`: the receiver picks its own `seq` to avoid the host's, and
  holds a host request that would match one of its own until that one is answered.
- The in-flight list also lets the receiver answer `NODE_LOST` right away when a link drops,
  instead of leaving the host to time out. An entry with no answer after 5 s is forgotten.

### 4.2 Events

Every event from a node (`PREVIEW_FFT`, `PREVIEW_RAW` on Preview, `BULK_DATA`, `BULK_END` on Bulk)
goes to the host with that node's `addr`, unchanged.

- The node's own `seq` counts its events, so the host sees any loss, over the air or in the
  receiver, as a `seq` gap.
- Each preview frame already describes itself (`t_us`, `rate_hz`, `rate_mhz`, RD-5): the receiver
  adds nothing but `addr`.
- If the USB host does not read fast enough, the receiver drops **preview** events first and
  counts the drops per node (`R_GET_STATUS`), so the host can tell receiver drops from air loss.

### 4.3 Every node at once: `addr` 0xFF

The receiver sends the request to each connected node in turn, unchanged, and each node's
response comes back with its own `addr` (**RP-3**).

- For `REC_START_ALL` (P-1): one frame from the host, the same session ID and `start_at_us` to
  every node, sent within a few connection events of each other.
- Also handy for `REC_STOP`, `REC_STATUS`, `GET_TIME`, `SET_PREVIEW`.
- The host learns how many responses to expect from `R_GET_STATUS` or the `R_NODE_STATE` events.
  With no node connected the receiver answers once, with `addr` 0xFF and `NO_NODE`.
- Not dangerous for `ERASE_ALL_CONFIRM`: each node checks its own random nonce, so a broadcast
  confirm fails with `BAD_CONFIRM` on every node.

### 4.4 Download

A download is an ordinary `SESS_READ` to one node: its response, then `BULK_DATA` and one
`BULK_END`, all forwarded with the node's `addr`. The receiver follows it to schedule the radio:

- **One download at a time** (handoff §3). A `SESS_READ` to another node while one runs gets
  `DOWNLOAD_ACTIVE`. The download is over at `BULK_END`, at `NODE_LOST`, or after 5 s without a
  chunk (the node's stall rule, protocol.md 5.3).
- While it runs, the receiver gives that node a short connection interval (the node asks for
  7.5–15 ms) and the others longer ones; details and numbers in R5. The node already pauses its
  own preview (P-4); the other nodes' previews continue.
- **Bulk data is never dropped silently by the receiver.** It holds BLE reception rather than
  drop chunks while USB is slow. If a chunk is lost anyway, the host sees a missing offset or a
  block CRC error and re-reads that block (`SESS_READ` mode 1), as it already does.
- If the host stops reading altogether (tool killed), the receiver stops taking chunks, and after
  5 s the node cancels the download by itself.

Target: the BLE rate measured with the PC (131–142 kB/s), measured through the receiver in R4.

## 5. Receiver commands (`addr` 0x00)

Requests and responses use the node frame format; IDs 0x80–0xBF are requests and 0xF0–0xFF
events, so they never overlap the node's IDs. State-changing commands (`R_SCAN`, `R_SET_NODES`,
`R_SET_TIME`, `R_REBOOT`, `R_ENTER_UF2`) follow the node's retry rule: a repeated `(id, seq)`
within 5 s gets the stored response and is not run again.

| ID | Name | Request | Response |
| --- | --- | --- | --- |
| 0x80 | `R_GET_VERSION` | — | see below |
| 0x81 | `R_GET_STATUS` | — | see below |
| 0x82 | `R_SCAN` | u16 `duration_s` (0 = stop) | — |
| 0x83 | `R_GET_NODES` | — | u8 `count`, u8 `node_id` × `count` |
| 0x84 | `R_SET_NODES` | u8 `count` (0–8), u8 `node_id` × `count` | — |
| 0x85 | `R_SET_TIME` | i64 `utc_us`, u8 `mode` (0 step, 1 slew) | i32 `offset_us` |
| 0x86 | `R_GET_TIME` | — | see below |
| 0x8E | `R_REBOOT` | — | — |
| 0x8F | `R_ENTER_UF2` | — | — |

**`R_GET_VERSION`** response: u8 `major`, u8 `minor`, u8 `patch`, u8 `relay_protocol_version`
(1), char[8] `extra`, char[8] `git_hash`, u16 `max_envelope_len` (host to receiver: 65), u8
`max_nodes` (4). Same layout as the node's `GET_VERSION`, plus `max_nodes`.

**`R_GET_STATUS`** response: u8 `clock_state` (as `R_GET_TIME`), u8 `scanning`, u8 `count`, then
`count` node entries of 26 bytes, one per connected or connecting node:

| Type | Field | Notes |
| --- | --- | --- |
| u8 | `slot` | 0–3, the receiver's connection slot |
| u8 | `node_id` | |
| u8 | `wheel` | From the node's `GET_IDENTITY` (1 FL, 2 FR, 3 RL, 4 RR; 0 unknown) |
| u8 | `link_state` | 0 connecting, 1 setting up (MTU, PHY, discovery, subscriptions), 2 ready |
| u8[6] | `bt_addr` | Little-endian, as Zephyr gives it |
| u8 | `bt_addr_type` | 0 public, 1 random |
| i8 | `rssi_dbm` | Last read |
| u16 | `interval_1250us` | Connection interval, in units of 1.25 ms |
| u8 | `phy` | Bit 0 1M, bit 1 2M; TX in the low nibble, RX in the high nibble |
| u16 | `att_mtu` | |
| u32 | `events_forwarded` | Node events sent to the host |
| u32 | `events_dropped` | Node events dropped in the receiver (USB too slow) |
| u8 | reserved | 0 |

**`R_SCAN`**: scans for SISMO nodes (service UUID or name `SISMO*`) for `duration_s` seconds, while
keeping its connections, and sends an `R_SCAN_RESULT` event for each node seen, once per scan.
For the bench and for setting up the node list; the receiver does not need it to connect (section
6).

**`R_GET_NODES` / `R_SET_NODES`**: the list of `node_id`s the receiver connects to, kept in
settings (section 6). An empty list means any SISMO node with a `node_id` from 1 to 254.

**`R_SET_TIME`, `R_GET_TIME`**: section 7. `R_GET_TIME` response: i64 `now_us`, u8 `clock_state`
(0 not set, 1 set), u32 `ms_since_set`, i32 `last_offset_us`.

**`R_ENTER_UF2`**: reboots into the UF2 bootloader, as a double-tap on reset does, so the ZUBoard
or the PC can update the receiver without touching it (**RP-6**). The Adafruit bootloader enters
UF2 mode when the application writes 0x57 to `GPREGRET` before resetting; to be checked on our
board in R4.

### 5.1 Receiver events

| ID | Name | Payload |
| --- | --- | --- |
| 0xF0 | `R_NODE_STATE` | u8 `node_id`, u8 `slot`, u8 `link_state` (0 down, 2 ready), u8 `reason` (HCI disconnect reason when down, else 0), u8 `wheel` |
| 0xF1 | `R_SCAN_RESULT` | u8[6] `bt_addr`, u8 `bt_addr_type`, i8 `rssi_dbm`, u8 `node_id` (0 if the name is `SISMO`), u8 `flags` (bit 0 connected, bit 1 in the node list, bit 2 duplicate `node_id`), char[16] `name` |
| 0xF2 | `R_LOG` | Only if the log goes in the relay protocol (RP-7): u8 `level`, then text |

`seq` counts each event stream from 0 at boot, as for the node's events.

## 6. Which nodes the receiver connects to

Proposal (**RP-4**, open question in handoff §7):

- The receiver keeps a list of up to 8 `node_id`s in settings (`R_SET_NODES`). It connects to
  listed nodes only, up to 4 at a time, and reconnects to them on its own after a link loss.
- **An empty list means any SISMO node** with a `node_id` from 1 to 254, the first 4 found. That
  is the bench default, and it changes nothing until a second SISMO set exists.
- Nodes still at `node_id` 0 are reported by `R_SCAN` but never connected.
- Two nodes with the same `node_id`: the receiver keeps the first and reports the second with the
  duplicate flag in `R_SCAN_RESULT`.
- Once node step 10 adds bonding (RD-6), the bond replaces the name check; the list stays as the
  selection of which bonded nodes to use.

## 7. Clock and time beacon

Interface only here; the method (beacon period, filtering, slew limits) is designed in R6 with
node step 9.

- **One time base:** UTC in µs, the same as the node's `central_time_us`, `start_at_us` and the
  log's `t0_us`. SISMO_web works in GPS-derived UTC (contract.md), so the backend sets the
  receiver clock from GPS time (**RP-5**).
- **Free-running between settings** on the nRF52840's crystals; their real accuracy is measured
  in R6, not assumed.
- **`R_SET_TIME`**: `utc_us` is the time when the receiver gets the frame. The response's
  `offset_us` is the receiver clock minus `utc_us`, before the change.
  - mode 0 (step) sets the clock at once: for the first setting, before any recording.
  - mode 1 (slew) moves the clock toward the new time gradually, so the time the nodes follow
    never jumps (RD-4 amendment). For the backend's periodic corrections.
  - The USB delay (about 1 ms, varying) does not matter for the sync between the nodes: they all
    follow the receiver's clock, whatever its offset from UTC. It only shifts the node data
    against the GPS track by about a millisecond, far below what the speed plot can show.
- **No beacon before the clock is set.** The nodes stay unsynced, and a `REC_START_ALL` with a
  future start time gets `NOT_SYNCED` from each node, as the node protocol already says.
- After the clock is set, the receiver sends `SYNC_BEACON` to every ready node (period and
  filtering in R6). The host may not send `SYNC_BEACON` itself (`RELAY_REFUSED`).
- Possible later: the GNSS module's PPS output on a XIAO pin for a much more exact UTC (one wire
  and a timer capture). Not needed for the 1 ms target between nodes.

## 8. Finding the port, and the log

- The receiver enumerates as VID/PID 0x2FE3 / 0x0005, product "SISMO receiver" (R1), with the chip
  ID as USB serial number. The host finds it by VID/PID or product, never by COM number.
- **Log: a second CDC-ACM port** (**RP-7**, open question in handoff §7):
  - interface 0 = relay protocol, interface 2 = text log (the R1 port today);
  - Linux: `/dev/serial/by-id/usb-SISMO_SISMO_receiver_<serial>-if00` for the relay, `-if02` for
    the log; Windows: two "USB Serial Device" ports, told apart by interface number (`MI_00`,
    `MI_02`);
  - the log can be read with any terminal, also when the relay is broken, and it costs the relay
    no bandwidth;
  - the alternative, `R_LOG` events on the single port, saves one port but needs the tool to read
    the log, and mixes log text into the data stream.
- Throughput note for R4: on the node, Zephyr's CDC-ACM class managed 110 kB/s at 64 MHz (protocol
  5.3), below the 131–142 kB/s a BLE download needs. The nRF52840 runs at 64 MHz, so the relay
  port will likely need the node's copy of the class (`sismo_cdc_acm.c`, large bulk IN
  transfers). Measured in R4 before deciding.

## 9. Examples

Real bytes (CRC-16/CCITT-FALSE over the frame, COBS as in `sismo_dl.py`).

`GET_VERSION` from the host to node 3, `seq` 5:

```
frame:     06 00  10  05  8f f0
envelope:  03  06 00 10 05 8f f0
on wire:   00  03 03 06 05 10 05 8f f0  00
```

`R_GET_TIME` to the receiver, `seq` 9:

```
envelope:  00  06 00 86 09 4e 83
on wire:   00  01 02 06 05 86 09 4e 83  00
```

`REC_STATUS` with `seq` 1 to node 7, which is not connected: the receiver answers `NO_NODE`
(0x20), with node 7's address and the request's `id` and `seq`:

```
envelope:  07  07 00 23 01 20 1d be
on wire:   00  03 07 07 06 23 01 20 1d be  00
```

## 10. Proposals to decide

| # | Question | Proposal |
| --- | --- | --- |
| RP-1 | How the host names a node | By `node_id` (1–254); 0x00 the receiver, 0xFF every connected node. Not by slot or BLE address |
| RP-2 | CRC over the envelope | None: the frame's own CRC and `len` plus USB's packet CRC cover it (section 2) |
| RP-3 | Fan-out to every node | `addr` 0xFF: the receiver sends the request to each node, each answers with its own address |
| RP-4 | Which nodes to connect (handoff §7) | A list of `node_id`s in settings; empty = any SISMO node with an ID |
| RP-5 | Who owns the time base (handoff §7) | The ZUBoard sets the receiver clock from GPS UTC (step once, then slew); the receiver beacons it to the nodes; no beacon before it is set |
| RP-6 | Updating the receiver | `R_ENTER_UF2`, so the ZUBoard or PC can start the UF2 bootloader without a double-tap |
| RP-7 | Log (handoff §7) | A second CDC-ACM port, text, interface 2; the relay on interface 0 |
| RP-8 | `PREVIEW_FFT` to SISMO_web `spectrum` (handoff §7, RD-1 follow-up) | In the SISMO_web backend; the receiver forwards node frames unchanged |

No change to the node protocol is needed for any of these.

## 11. Host side (for R4)

- `sismo_dl.py` gets a receiver mode: it wraps each request in an envelope for the chosen node,
  and unwraps by `addr`, so every existing command and the download work through the receiver
  unchanged. Proposed: `--receiver [--node <node_id>]`.
- The SISMO_web backend reads the same port: preview events by `addr` (via the node's wheel),
  `R_NODE_STATE` for which sensors are present, and `R_SET_TIME` from GPS.
