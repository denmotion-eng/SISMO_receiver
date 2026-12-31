# Relay protocol (v1)

Status: **approved v1** (step R2, decisions by Denis 2026-12-23; RP-3 and RP-5 with changes;
RP-9 to RP-12 added the same day; RP-13, GPS quality in `R_SET_TIME`, added 2026-12-28 in R6.
`R_SET_TIME` and `R_GET_TIME` answered `UNSUPPORTED` until then; RP-14, per-node `sync_state` and
the all-or-none `REC_START_ALL`, added the same day. `R_NODE_STATE` grows by one byte, so
`relay_protocol_version` becomes 2 with R6). RP-15 (R7, 2026-12-30): `R_START_RESULT`, the last
start-all in `R_GET_STATUS` and `NO_CLOCK`, so `relay_protocol_version` 3). Relay protocol 4 (R8,
2026-12-30, design approved in SISMO_node `docs/security.md` section 5): bonding with the nodes,
`security` and `pair_error` in `R_NODE_STATE`, `security` and the refused nodes in
`R_GET_STATUS`, `R_GET_BONDS` and `R_UNPAIR`.
Implementation starts in step R4. The decisions **RP-n** are listed in section 10. The clock
details (section 7) are designed in R6 with node step 9.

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
| Host to the receiver (any `addr`) | 495 | 496 | The node's Command characteristic takes requests up to 495 bytes (SISMO_node step 10b-3, for `DFU_SMP`; 64 before, and 64 and 65 here before then); receiver requests are shorter |
| Node to host | 495 | 496 | ATT MTU 498 − 3 (the node sizes its events to the MTU) |
| Receiver to host | 512 | 513 | Receiver responses and events (section 5) |

- A node request longer than 495 bytes is answered `RELAY_REFUSED` (section 3), and so is one
  longer than that node's link takes (ATT MTU − 3, if the MTU exchange gave less than 498).
- The host reads the limit from `R_GET_VERSION` (`max_envelope_len`): a receiver before this
  change says 65. The relay protocol version is unchanged (4): the limit was already reported.
- A node before step 10b-3 still takes 64 bytes: a longer request reaches it but is refused by its
  GATT server, and no response comes (write without response). The PC tool says so.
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
| 0x23 | `RELAY_REFUSED` | A node address | The host may not send this through the receiver: `SYNC_BEACON` (the receiver is the only beacon source, section 7), a request over 495 bytes or over the node link's MTU, or a command not allowed to every node at once (section 4.3) |
| 0x24 | `DOWNLOAD_ACTIVE` | A node address | `SESS_READ` while another node is downloading through the receiver (section 4.4) |
| 0x25 | `GPS_NOT_READY` | `R_SET_TIME` mode 0 | The GPS quality check has not passed long enough for a first step (section 7, GPS quality) |
| 0x26 | `NOT_ALL_SYNCED` | `REC_START_ALL` to 0xFF | Not every ready node is locked to the receiver clock: nothing was sent to any node (section 4.3, RP-14) |
| 0x27 | `NO_CLOCK` | `REC_START_ALL` to 0xFF | The receiver clock is not set: nothing was sent to any node. Only a start now with `allow_unsynced` goes through (RP-12, RP-15) |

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

The receiver sends the request to each ready node in turn, unchanged, and each node's response
comes back with its own `addr` (**RP-3**).

- For `REC_START_ALL` (P-1): one frame from the host, the same session ID and `start_at_us` to
  every node, sent within a few connection events of each other.
- **`REC_START_ALL` starts every node or none** (**RP-14**, decided by Denis 2026-12-28). Unless
  the request sets `allow_unsynced` (node step 9, the user confirmed an unsynced start), the
  receiver first reads `GET_TIME` from every ready node, fresh, not from its 2 s poll. Only if
  every one answers `sync_state` 2 (locked) does it send `REC_START_ALL`. Otherwise it sends
  nothing to any node and answers once per ready node, with that node's `addr` and
  `NOT_ALL_SYNCED` (0x26), so the host gets the usual one response per node and knows that none
  started. The host then shows which nodes are not locked (`sync_state` in `R_GET_STATUS`).
  - The check adds one or two connection intervals (30–60 ms) before the start; the host picks
    `start_at_us` with that margin. Built in R7 (2026-12-30): the receiver asks each ready node
    for `GET_TIME` at once (a poll already in flight finishes first) and waits up to 500 ms for
    one answer from each; no answer in time counts as not locked. Measured on one DK node:
    31–111 ms.
  - A future `start_at_us` less than 200 ms ahead of the receiver clock is refused before the
    check, `BAD_PARAM` (0x03) for each ready node, nothing sent (R7). While the receiver clock
    is not set, the start is refused with `NO_CLOCK` for each node, except a start now with
    `allow_unsynced` (RP-15). After the check the receiver looks again: with less than 50 ms left it
    sends nothing and answers `BAD_PARAM` for each, so no node is left near its own minimum,
    some starting and some refusing. The node itself wants 10 ms to 60 s (node `protocol.md` 5.2). Hosts
    should give 1 s or more: with 4 nodes the check can take longer than with one.
  - With `allow_unsynced` there is no check, but a future `start_at_us` still needs each node
    locked (the node answers `NOT_SYNCED`).
  - A node that drops between the check and the start still answers for itself (`NOT_SYNCED` or
    `NODE_LOST`): the check narrows the window, the node's own check stays the backstop.
  - Applies to nodes whose protocol has time sync (node step 9, from `GET_VERSION`); until then
    the fan-out is as before.
  - "Every ready node" is the nodes connected and ready now. A node in the list that is not
    connected does not stop the start (decided by Denis 2026-12-30): the host warns the user
    which listed node is missing (SISMO_web, from the node list and `R_GET_STATUS`), and the
    session starts on the nodes that are there.
  - Whatever happens, the receiver then sends one `R_START_RESULT` (section 5.1): which nodes
    started, and whether the start split (some started, some refused) or is incomplete (RP-15).
- **One frame must never erase, update or renumber every node at once.** These commands to 0xFF
  are answered once, with `addr` 0xFF and `RELAY_REFUSED`, and nothing is sent to any node:

  | Refused to 0xFF | Why |
  | --- | --- |
  | `SESS_ERASE`, `ERASE_ALL_PREPARE`, `ERASE_ALL_CONFIRM` | Erase |
  | `ENTER_DFU` | Update |
  | `SET_IDENTITY` | Renumber: every node would get the same `node_id` |
  | `SESS_READ` | One download at a time (section 4.4) |

- Allowed: `REC_START_ALL`, `REC_STOP`, `REC_STATUS`, `GET_TIME`, `SET_PREVIEW`, `SET_RATE`,
  `SET_RANGE` (the same settings on every node), and the read-only commands (`GET_*`,
  `SELF_TEST`, `SESS_LIST`).
- The list of allowed commands is closed: anything else to 0xFF is refused, today `REC_START`,
  `SESS_READ_ABORT` and `REBOOT`, and any ID the receiver does not know. A command added to the
  node protocol later is refused to 0xFF until this section allows it.
- The host learns how many responses to expect from `R_GET_STATUS` or the `R_NODE_STATE` events.
  With no node ready the receiver answers once, with `addr` 0xFF and `NO_NODE`.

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
within 5 s gets the stored response and is not run again; `R_UNPAIR` (R8) too.

| ID | Name | Request | Response |
| --- | --- | --- | --- |
| 0x80 | `R_GET_VERSION` | — | see below |
| 0x81 | `R_GET_STATUS` | — | see below |
| 0x82 | `R_SCAN` | u16 `duration_s` (0 = stop) | — |
| 0x83 | `R_GET_NODES` | — | u8 `count`, u8 `node_id` × `count` |
| 0x84 | `R_SET_NODES` | u8 `count` (0–8), u8 `node_id` × `count` | — |
| 0x85 | `R_SET_TIME` | i64 `utc_us`, u8 `mode` (0 step to GPS, 1 GPS sample, 2 host clock), u8 `fix_type`, u8 `num_sv`, u8 `gps_flags`, u32 `t_acc_ns` (GPS quality, section 7) | i32 `offset_us`, u8 `applied`, u8 `gps_quality` |
| 0x86 | `R_GET_TIME` | — | see below |
| 0x87 | `R_GET_BONDS` | — | u8 `count`, u8 `max` (8), `count` × (u8[6] `bt_addr`, u8 `bt_addr_type`, u8 `node_id` last seen at that address, 0 unknown) |
| 0x88 | `R_UNPAIR` | u8[6] `bt_addr`, u8 `bt_addr_type` (0xFF: every bond) | u8 bonds `left` |
| 0x8E | `R_REBOOT` | — | — |
| 0x8F | `R_ENTER_UF2` | — | — |

**`R_GET_VERSION`** response: u8 `major`, u8 `minor`, u8 `patch`, u8 `relay_protocol_version`
(1 in R4 and R5, 2 from R6, 3 from R7, 4 from R8), char[8] `extra`, char[8] `git_hash`, u16 `max_envelope_len` (host to
receiver: 65), u8
`max_nodes` (4). Same layout as the node's `GET_VERSION`, plus `max_nodes`.

**`R_GET_STATUS`** response: u8 `clock_state` (as `R_GET_TIME`), u8 `scanning`, u8 `count`, then
`count` node entries of 27 bytes (26 before relay protocol 4), one per connected or connecting
node, then u8 `dup_count` and `dup_count` duplicate entries of 8 bytes (below), then u8
`last_len` and the last start-all: u32 `age_ms` (since its `R_START_RESULT`) and that event's
payload, `last_len` bytes in all, 0 if there was none since boot (relay protocol 3, RP-15), then
(relay protocol 4) u8 `refused_count` and that many refused entries of 9 bytes (below). At most
4 + 4 + 4 entries and 4 nodes in the last start-all: 209 bytes. A host that reconnects reads
there whether the last start split. A host reads `relay_protocol_version` first: the entry
size depends on it.

Node entry:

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
| u8 | `sync_state` | The node's `GET_TIME` `sync_state`: 0 none, 1 acquiring, 2 locked; 0xFF not known yet. Read by the receiver (section 7, RP-14) |
| u8 | `security` | Relay protocol 4: 0 not encrypted (still setting up), 1 encrypted, 2 encrypted and bonded (section 6.1) |

Duplicate entry: a node seen advertising a `node_id` that a connected node already has, so it is
not connected (section 6). Kept until the receiver reboots or the duplicate is not seen for 60 s.

| Type | Field | Notes |
| --- | --- | --- |
| u8 | `node_id` | |
| u8[6] | `bt_addr` | Of the node not connected |
| u8 | `bt_addr_type` | |

Refused entry (relay protocol 4): a node in its 60 s back-off after a refusal (section 6.1).

| Type | Field | Notes |
| --- | --- | --- |
| u8 | `node_id` | |
| u8[6] | `bt_addr` | |
| u8 | `bt_addr_type` | |
| u8 | `pair_error` | As in `R_NODE_STATE` |

The receiver sees duplicates while it scans: on `R_SCAN`, and on its own while a listed node is
missing (section 6). With all 4 slots ready and no `R_SCAN`, it does not scan and sees none.

**`R_SCAN`**: scans for SISMO nodes (service UUID or name `SISMO*`) for `duration_s` seconds, while
keeping its connections, and sends an `R_SCAN_RESULT` event for each node seen, once per scan.
For the bench and for setting up the node list; the receiver does not need it to connect (section
6). A connected node does not advertise (it takes one connection), so `R_SCAN` sees only nodes
not connected.

**`R_GET_NODES` / `R_SET_NODES`**: the list of `node_id`s the receiver connects to, kept in
settings (section 6). An empty list means any SISMO node with a `node_id` from 1 to 254.

**`R_SET_TIME`, `R_GET_TIME`**: section 7. `R_GET_TIME` response:

| Type | Field | Notes |
| --- | --- | --- |
| i64 | `now_us` | Receiver clock |
| u8 | `clock_state` | 0 not set, 1 locking, 2 locked, 3 holding, 4 free-running |
| u8 | `time_source` | 0 none, 1 GPS, 2 host clock |
| u8 | `hold_flags` | Bit 0 a node is recording, bit 1 GPS lost, bit 2 out of tolerance |
| u32 | `ms_since_gps` | Since the last valid GPS sample; 0xFFFFFFFF = none since boot |
| i32 | `last_offset_us` | Offset of the last sample, receiver minus GPS |
| i32 | `max_offset_us` | Largest offset (by magnitude, with its sign) since holding or free-running began; 0 otherwise |
| i32 | `rate_ppb` | Rate correction now applied to the crystal, in parts per billion |
| u8 | `gps_quality` | Of the last GPS sample: 0 not usable, 1 usable, 2 good (section 7, GPS quality) |
| u8 | `gps_good_run` | GPS samples in a row of quality 2, up to 255. The first step (mode 0) needs `M` (10) |

**`R_GET_BONDS`, `R_UNPAIR`** (relay protocol 4): the receiver's own bonds with the nodes
(section 6.1), so on its USB port only. `node_id` is the one last seen on a bonded link at that
address, kept in settings with the bonds. `R_UNPAIR` deletes the bond (or every bond), closes
that node's link and ends its back-off; `NOT_FOUND` if no bond has the address. The node keeps
its own bond, but refuses any pairing while its window is closed (SISMO_node SEC-1), so the
receiver pairs again only once the node's window is open (`pair --open` on the node's USB).

**`R_ENTER_UF2`**: reboots into the UF2 bootloader, as a double-tap on reset does, so the ZUBoard
or the PC can update the receiver without touching it (**RP-6**). The Adafruit bootloader enters
UF2 mode when the application writes 0x57 to `GPREGRET` before resetting; checked on our board
in R4 (the `XIAO-SENSE` drive appears).

### 5.1 Receiver events

| ID | Name | Payload |
| --- | --- | --- |
| 0xF0 | `R_NODE_STATE` | u8 `node_id`, u8 `slot`, u8 `link_state` (0 down, 2 ready), u8 `reason` (HCI disconnect reason when down, else 0), u8 `wheel`, u8 `sync_state` (as in `R_GET_STATUS`), u8 `security` and u8 `pair_error` (relay protocol 4, section 6.1; 8 bytes). Sent when a link goes ready or down, when a ready node's `sync_state` changes (RP-14), and (protocol 4) when a link ends in its set-up with a pairing error: then `link_state` 0 and `pair_error` not 0, for a node that was never announced ready |
| 0xF1 | `R_SCAN_RESULT` | u8[6] `bt_addr`, u8 `bt_addr_type`, i8 `rssi_dbm`, u8 `node_id` (0 if the name is `SISMO`), u8 `flags` (bit 0 connected, bit 1 in the node list, bit 2 duplicate `node_id`), char[16] `name` |
| 0xF2 | `R_START_RESULT` | u8 `req_seq` (the host's `REC_START_ALL` `seq`), u32 `session_id`, i64 `start_at_us`, u8 `outcome`, u8 `count`, then `count` × (u8 `node_id`, u8 `status`). Sent once per `REC_START_ALL` to 0xFF, after every node's answer (the node's or the receiver's on its behalf) or after 2 s. `status` is that answer's status, 0xFF if none came. `outcome`: 0 every node started; 1 none started (every node answered, none OK); 2 split: some started, some refused; 3 incomplete: a node never answered, so whether it started is not known. The host shows 2 and 3 to the user, with the nodes that did not start; the receiver does not stop the ones that did (RP-15) |

`seq` counts each event stream from 0 at boot, as for the node's events.

## 6. Which nodes the receiver connects to

Decided (**RP-4**, was an open question in handoff §7):

- The receiver keeps a list of up to 8 `node_id`s in settings (`R_SET_NODES`). It connects to
  listed nodes only, up to 4 at a time, and reconnects to them on its own after a link loss.
- **An empty list means any SISMO node** with a `node_id` from 1 to 254, the first 4 found. That
  is the bench default, and it changes nothing until a second SISMO set exists.
- Nodes still at `node_id` 0 are reported by `R_SCAN` but never connected.
- Two nodes with the same `node_id`: the receiver keeps the first and reports the second in
  `R_GET_STATUS` (duplicate entries) and, during an `R_SCAN`, with the duplicate flag in
  `R_SCAN_RESULT`.
- Once node step 10 adds bonding (RD-6), the bond replaces the name check; the list stays as the
  selection of which bonded nodes to use (section 6.1).

### 6.1 Bonding (step R8, relay protocol 4)

Designed in SISMO_node `docs/security.md` section 5 (approved by Denis 2026-12-30); the node side
is node step 10a (node protocol 3).

- **Security first.** Right after a connection the receiver asks for security level 2: a bonded
  node encrypts with the stored key; a new one pairs (LE Secure Connections, Just Works) and the
  receiver keeps the bond in settings (up to 8). The MTU, data length, discovery and subscriptions
  follow, as before. The receiver connects only to nodes its list allows (section 6), so it pairs
  only with those (any SISMO node while the list is empty).
- **Refusals back off.** A node that refuses pairing (its window is closed and it has no bond with
  the receiver) or that never establishes the connection (its accept list filters the receiver
  out) is not tried again for 60 s. It is reported in `R_NODE_STATE` (down, `pair_error`) and in
  the refused entries of `R_GET_STATUS` while its back-off runs.
- **Key missing.** A node that dropped its bond with the receiver (`unpair` on its USB): the
  receiver deletes its own bond for that node, closes the link and pairs at the next connection.
  That works only while the node's window is open; else the next try is refused and backs off.
- `pair_error`: 0 none; else Zephyr's `bt_security_err`: 2 key missing, 6 pairing not allowed,
  9 unspecified (what the receiver sees when the node refuses because its window is closed); 0xFE
  no connection (the link ended with HCI 0x3E before encryption). A link that drops after it was
  encrypted is an ordinary loss: no back-off.
- **Replacing a receiver or a node:** SISMO_node `docs/security.md` section 5.

## 7. Clock and time beacon

Decided (**RP-5**, with Denis's rules). This section fixes the interface and the rules; the
method (beacon period, filter, thresholds, slew limits) is designed in R6 with node step 9. The
numbers in the node handoff §11 are starting values.

**Time base.** UTC in µs, the same as the node's `central_time_us`, `start_at_us` and the log's
`t0_us`. SISMO_web works in GPS-derived UTC (contract.md), so the ZUBoard backend sets the
receiver clock from GPS time. Between corrections the clock runs on the nRF52840's crystals;
their real accuracy is measured in R6, not assumed.

**Time source.** The receiver records where its time came from, and reports it (`time_source`
in `R_GET_TIME`):

| `time_source` | Name | Set by | UTC |
| --- | --- | --- | --- |
| 0 | none | Not set since boot | — |
| 1 | GPS | `R_SET_TIME` modes 0 and 1, used only when the GPS quality check passes (below) | A few ms (NAV-PVT latency and USB delay) |
| 2 | host clock | `R_SET_TIME` mode 2: the host's own clock, for running **without GPS** | As good as the host's clock |

- The host never sends its own clock as GPS time (modes 0 and 1); the receiver cannot check
  where a time comes from, so this is a rule for the host.
- **Without GPS (mode 2) is a permanent mode, not a bench trick** (**RP-9**): on the
  bench, and in the field when GPS gives no valid time (dead antenna, parking garage). The host
  chooses it, for example when GPS has no valid time after a timeout, or when told to. Sync
  between the nodes works exactly as with GPS, because the nodes follow the receiver's clock
  whatever its source; only the absolute UTC is approximate, and the backend marks the session
  so.
- The mode lasts until the host leaves it: GPS samples arriving meanwhile are measured (their
  offset is reported) but never switch the source on their own. The host moves to GPS with a
  step (mode 0), allowed only while no node records. It lasts until the receiver reboots, like
  any clock setting.

**Without any clock: "grab" mode** (**RP-12**). The host never sends `R_SET_TIME`, so
the receiver stays in `clock_state` 0 (not set) and sends no beacons. Each node records on its
own clock:

- `REC_START` to each node, or `REC_START_ALL` with `start_at_us` = 0 (start now) to 0xFF.
  Neither needs a synced clock. From node step 9 the request must set `allow_unsynced`, after the
  user confirms (SISMO_receiver `timesync.md` section 5, decided 2026-12-28).
- Block times are µs since that node's boot, with `TIME_SYNCED` clear (node log_format.md 3.3):
  exact for one node's own timeline, but not comparable between nodes or with UTC.
- Preview events and downloads work as usual, and the host can stamp each preview event with its
  own clock when it arrives, if it needs a wall-clock time.
- It is the default after boot. To get back to it after a clock was set, reboot the receiver
  (`R_REBOOT`); the nodes then miss beacons and drop their sync after their own timeout (node
  step 9).
- Also works with no receiver at all: one node over USB, or with the PC as central.

**The receiver clock is tuned like a PLL, before recording** (as the node clock in the node
handoff §11: acquire, lock, track). The host sends GPS time samples; the receiver fits its offset
and rate against them, so only tiny corrections remain once a recording runs, and the loop
cannot oscillate.

| `clock_state` | Name | When | GPS samples | Beacons |
| --- | --- | --- | --- | --- |
| 0 | not set | No `R_SET_TIME` since boot | — | None |
| 1 | locking | GPS: offset and rate being fitted (acquire), then a slow loop until the error stays small (lock) | Applied; steps allowed | None until the first lock |
| 2 | locked | GPS: error and rate estimate stable | Applied, as slew only | Sent to every ready node |
| 3 | holding | GPS was locked, and corrections are not applied now: `hold_flags` says why (below) | Measured, **not applied**: the clock runs unchanged at its last fitted rate | Sent |
| 4 | free-running | Host clock (mode 2): never corrected, until the host steps to GPS (mode 0) | Measured, never applied | Sent, from the moment it is set |

- **Beacons start at the first lock** with GPS, or at once with the host clock (nothing to
  tune), so the nodes never follow a clock that is still being tuned. Until then a
  `REC_START_ALL` with a future start time gets `NOT_SYNCED` from each node, as the node protocol
  already says. The same after any later step to GPS, a mode 0 or an automatic one (loss of lock,
  leaving holding): `epoch` changes, and beacons stop until the receiver is locked again
  (decided 2026-12-29). A slew keeps them.
- **Once beacons have started, only slew** changes the receiver clock, so the time the nodes
  follow never jumps (RD-4 amendment). The exception is a step while no node records (below).
- **"Recording"** counts states 1 (recording) and 2 (waiting for `start_at_us`) of the node's
  `REC_STATUS`. The receiver learns it from the `REC_START`, `REC_START_ALL` and `REC_STOP`
  responses it forwards, and from `REC_STATUS` requests of its own (on connect and every few
  seconds), which also catch a session that ends by its `duration_s`. A node that disconnects
  while recording most likely keeps recording to flash: it still counts as recording until it
  reconnects and reports otherwise.

**Holding** (`clock_state` 3). The clock runs on unchanged, at its last fitted rate; beacons go
on, so the nodes see nothing change. `hold_flags` gives the reasons, any number at a time:

| Bit | Reason | Starts | Ends |
| --- | --- | --- | --- |
| 0 | A node is recording | A node reports recording | No node records any more |
| 1 | GPS lost | No GPS sample of quality 1 or 2 for `T_gps` (starting value 5 s; the backend sends one sample a second) | `M` (10) samples of quality 2 in a row |
| 2 | Out of tolerance | Filtered offset from GPS above `E_max` (starting value 1 ms, the sync target). The filtered offset is the mean of the last 10 envelope points (about 50 s; decided 2026-12-29), so a few late samples (USB delay) never count | Back under `E_max`, or corrected after the recording |

- **Bit 0, recording:** the receiver stops taking corrections from GPS and holds its rate, so two
  loops (receiver on GPS, nodes on the receiver) never run on top of each other.
- **Bit 1, GPS lost:** the clock follows on unchanged. GPS lost before the first lock: the clock
  stays in locking with no beacons, and the host may switch to the host clock (mode 2).
- **Bit 2, out of tolerance:** GPS and the receiver disagree by more than the sync target: the
  crystal drifted further than expected, or GPS jumped (bad fix, leap second). This is the
  **loss of lock**. While recording nothing is corrected (bit 0 wins); the flag only says the
  session's UTC is off by more than `E_max`. With no node recording the receiver does not hold:
  it goes back to locking at once and corrects. The size of the correction is the latest envelope
  point (the mean would dilute a sudden jump). Up to `S` (starting value 10 ms) it slews, and the
  nodes stay synced; above `S` it steps (the nodes told to drop their sync, below), and beacons
  stop until the receiver is locked again (decided 2026-12-29).
- **Leaving holding**, once no bit is set: back to locked, catching up by slew. If the filtered
  offset is above `S`, a step instead, allowed because no node records, then locking again with
  no beacons until locked, as above.
- `T_gps`, `E_max`, `S` and the slew limit are starting values, set in R6 from measurements.

**Knowing afterwards how far the clock was from GPS.** While holding or free-running, every GPS
sample is still measured: the `R_SET_TIME` response gives `offset_us` with `applied` = 0, and
`R_GET_TIME` keeps the largest offset of the current hold. The backend logs every response with
the session (GPS time, `offset_us`, `applied`). Afterwards:

- the session shows, as a curve, how far the nodes' time base (the receiver clock) was from UTC
  during the whole recording, and whether it ever went out of tolerance;
- if lining up the vibration data with the GPS track ever needs better than that, the PC tool
  corrects the node timestamps by that curve, offline; across a GPS gap it interpolates between
  the offsets measured before and after (the crystal drifts slowly and smoothly);
- a session recorded on the host clock gets the same curve from the moment GPS returns, so its
  UTC can be fixed afterwards too;
- node-to-node alignment needs none of this: all nodes follow the same receiver clock.

**GPS quality** (**RP-13**, decided by Denis 2026-12-28; the check is in the receiver). The PLL
of section 7 never starts, and never takes a sample, on a GPS time the module itself does not
trust. The backend copies the module's own quality fields into every mode 0 and mode 1
`R_SET_TIME`, and the receiver grades each sample:

| `R_SET_TIME` field | From (u-blox M10, UBX-21035062) | Meaning |
| --- | --- | --- |
| `fix_type` | NAV-PVT `fixType` | 0 no fix, 1 dead reckoning only, 2 2D, 3 3D, 4 GNSS + dead reckoning, 5 time only |
| `num_sv` | NAV-PVT `numSV` | Satellites used in the solution |
| `gps_flags` bit 0 | NAV-PVT `valid.validDate` | Valid UTC date |
| `gps_flags` bit 1 | NAV-PVT `valid.validTime` | Valid UTC time of day |
| `gps_flags` bit 2 | NAV-PVT `valid.fullyResolved` | UTC time of day fully resolved, no seconds uncertainty |
| `gps_flags` bit 3 | NAV-PVT `flags.gnssFixOK` | Valid fix, within the module's DOP and accuracy masks |
| `gps_flags` bit 4 | NAV-TIMEUTC `valid.validUTC` | Valid UTC: leap seconds known. NAV-PVT has no such flag, and the M10 interface description says `fullyResolved` "cannot be used to check if time is completely solved"; the backend enables NAV-TIMEUTC and uses the one of the same epoch (same `iTOW`) |
| `t_acc_ns` | NAV-PVT `tAcc` | The module's time accuracy estimate, ns |

| `gps_quality` | Name | Condition (starting values, set in R6) |
| --- | --- | --- |
| 2 | good | `gps_flags` bits 0–4 all set, `fix_type` 3 or 4, `num_sv` ≥ 6, `t_acc_ns` ≤ 1,000 |
| 1 | usable | `gps_flags` bits 0–4 all set, `fix_type` 3 or 4, `num_sv` ≥ 4, `t_acc_ns` ≤ 10,000 |
| 0 | not usable | Anything else |

- **Starting needs good GPS for a while:** the first step (mode 0) is accepted only if that sample
  is good and the `M` samples before it (starting value 10, so 10 s) were all good:
  `gps_good_run` in `R_GET_TIME` tells the host when. Otherwise `GPS_NOT_READY`, nothing changes.
  The host sends mode 1 samples from boot, whatever their quality, so the receiver can count.
- **Locking and locked:** a sample of quality 1 or 2 is applied; quality 0 is measured and logged,
  never applied, and does not count as a GPS sample for `T_gps`: 5 s of it is GPS lost (hold bit 1).
- **Leaving GPS lost** needs `M` good samples in a row again, not the first usable one.
- The two levels (6 and 4 satellites, 1 and 10 µs) give hysteresis: the clock starts only on a
  strong fix, and is not dropped at once when a few satellites go behind a building.
- These fields say the module's time is good (tens of ns). They say nothing of the NAV-PVT message
  latency and the USB delay, which limit the receiver's UTC to a few ms; the lower-envelope filter
  handles those.
- Mode 2 (host clock): the quality fields are sent as 0 and ignored; `gps_quality` is 0.

**`R_SET_TIME`**: `utc_us` is the time when the receiver gets the frame. The response gives
`offset_us`, the receiver clock minus `utc_us` before any change, `applied` (1 if the sample
or step was used, 0 if only measured) and `gps_quality` (0, 1 or 2, as graded above).

| `mode` | Allowed | Refused |
| --- | --- | --- |
| 0, step to GPS time | Before beacons start. Once beacons run, only while no node records: the receiver tells the nodes to drop their sync and start over, and goes to locking | While any node records: status `RECORDING` (0x04). GPS quality not ready (this sample not quality 2, or fewer than `M` quality-2 samples in a row): `GPS_NOT_READY` (0x25) |
| 1, GPS correction sample | Always. Applied in locking and locked if its quality is at least 1 (usable); measured only in holding and free-running (`applied` = 0). Free-running stays free-running: GPS samples never switch the source on their own. Not set: only counted for `gps_good_run` | — |
| 2, set from the host clock (no GPS) | When not set, or while no node records (nodes told to drop their sync if beacons run). Goes to free-running, `time_source` 2 | While any node records: status `RECORDING` |

- The receiver's UTC is good to a few ms with NAV-PVT, to measure: the GPS message latency the
  backend estimates, plus the USB delay (about 1 ms, varying) (`clocks.md` 4.1). That does not
  matter for the sync between the nodes: they all follow the receiver's clock, whatever its
  offset from UTC. It only shifts the node data against the GPS track by a few ms, far below
  what the speed plot can show.

**Telling the nodes to drop their sync needs a node protocol change.** Today `SYNC_BEACON` has
no way to say "the time base changed, acquire again"; a node in track would slew slowly toward
the stepped time instead. Proposal, to make in SISMO_node first (with node step 9), not here: a
u8 `epoch` in `SYNC_BEACON`, which the receiver increments at each step after beacons have
started; a node that sees a new `epoch` drops its sync and acquires again (a step is allowed
there: it is not recording). Built on both sides in R6 and node step 9.

**Beacons are the receiver's.** After the first lock it sends `SYNC_BEACON` to every ready node;
the host may not send `SYNC_BEACON` itself (`RELAY_REFUSED`).

**Each node's lock, seen by the receiver** (**RP-14**). Every node locks on its own link,
independently of the others, onto the same receiver clock. The receiver reads `GET_TIME` from each
ready node every 2 s (starting value; the four reads staggered), as its own request, not forwarded
to the host, and keeps `sync_state` in its node table: `R_GET_STATUS` gives it per node, and
`R_NODE_STATE` is sent again when it changes. The same reads give the node's time against the
receiver's, for the log. `REC_START_ALL` to 0xFF uses a fresh read (section 4.3).

Possible later: the GNSS module's PPS output on a XIAO pin for a much more exact UTC (one wire and
a timer capture). Not needed for the 1 ms target between nodes.

## 8. Finding the port, and the log

- The receiver enumerates as VID/PID 0x2FE3 / 0x0005, product "SISMO receiver" (R1), with the chip
  ID as USB serial number. The host finds it by VID/PID or product, never by COM number.
- **Log: a second CDC-ACM port** (**RP-7**, was an open question in handoff §7):
  - interface 0 = relay protocol, interface 2 = text log (the R1 port today);
  - Linux: `/dev/serial/by-id/usb-SISMO_SISMO_receiver_<serial>-if00` for the relay, `-if02` for
    the log; Windows: two "USB Serial Device" ports, told apart by interface number (`MI_00`,
    `MI_02`);
  - the log can be read with any terminal, also when the relay is broken, and it costs the relay
    no bandwidth.
- **USB class (decided):** from R4 the relay port uses the node's copy of the CDC-ACM class
  (`SISMO_node/src/transport/usb/sismo_cdc_acm.c`, large bulk IN transfers), copied with a note
  of where it came from. Same reason as on the node: Zephyr's class reached only 110 kB/s at
  64 MHz (protocol.md 5.3), below the 131–142 kB/s of a BLE download, and the nRF52840 runs at
  64 MHz. The rate obtained is measured and reported in R4.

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

## 10. Decisions (Denis, 2026-12-23)

| # | Question | Decision |
| --- | --- | --- |
| RP-1 | How the host names a node | By `node_id` (1–254); 0x00 the receiver, 0xFF every connected node. Not by slot or BLE address |
| RP-2 | CRC over the envelope | None: the frame's own CRC and `len` plus USB's packet CRC cover it (section 2) |
| RP-3 | Fan-out to every node | `addr` 0xFF: the receiver sends the request to each node, each answers with its own address. **Changed:** erase, DFU, `SET_IDENTITY` and `SESS_READ` to 0xFF are refused (`RELAY_REFUSED`) and reach no node; one frame never erases, updates or renumbers every node (section 4.3) |
| RP-4 | Which nodes to connect (was handoff §7) | A list of `node_id`s in settings; empty = any SISMO node with an ID |
| RP-5 | Who owns the time base (was handoff §7) | The ZUBoard sets the receiver clock from GPS UTC; the receiver beacons it to the nodes. **Changed:** first setting only from a valid GPS time (defined by RP-13); receiver clock tuned like a PLL before recording (acquire, lock, track); step only before beacons start or while no node records (the nodes then drop their sync); slew only once beacons run; GPS corrections held while any node records; clock state not set / locking / locked / holding (section 7) |
| RP-6 | Updating the receiver | `R_ENTER_UF2`, so the ZUBoard or PC can start the UF2 bootloader without a double-tap |
| RP-7 | Log (was handoff §7) | A second CDC-ACM port, text, interface 2; the relay on interface 0 |
| RP-8 | `PREVIEW_FFT` to SISMO_web `spectrum` (was handoff §7, RD-1 follow-up) | In the SISMO_web backend; the receiver forwards node frames unchanged |

Also decided:

- Duplicate `node_id`s are reported in `R_GET_STATUS` too, not only in `R_SCAN_RESULT`.
- The relay port uses the node's CDC-ACM class copy (`sismo_cdc_acm.c`) from R4 (section 8).

- `SET_RATE` and `SET_RANGE` are allowed to 0xFF; the allowed list is closed (section 4.3).
- When GPS is lost, the receiver clock follows on unchanged at its last fitted rate (section 7,
  holding).

**Decided later the same day (Denis's requests, approved 2026-12-23):**

| # | Question | Decision |
| --- | --- | --- |
| RP-9 | Running without GPS, on the bench and in the field | `R_SET_TIME` mode 2 sets the clock from the host's clock, `time_source` 2; the clock then free-runs, never corrected, and beacons start at once. Permanent mode, not bench-only. It stays until the host steps to GPS (mode 0, only while no node records); GPS samples meanwhile are measured, never applied |
| RP-10 | What "loss of lock" is | Out of tolerance: the filtered offset from GPS (mean of the last 10 envelope points, replacing "`N` samples in a row", 2026-12-29) above `E_max` (1 ms). GPS lost: no valid sample for `T_gps` (5 s). Both hold the clock unchanged while a node records; with no node recording, out of tolerance re-locks at once. Starting values, set in R6 |
| RP-11 | Knowing afterwards that the clock did not follow GPS during a recording | Every GPS sample is still measured while holding or free-running (`offset_us`, `applied` = 0) and the backend logs it with the session; `R_GET_TIME` reports `hold_flags`, `max_offset_us`, `time_source`. The PC tool can correct UTC offline from that curve |
| — | When beacons start | At the first lock with GPS, at once with the host clock |

**Decided (approved 2026-12-23):**

| # | Question | Decision |
| --- | --- | --- |
| RP-12 | Recording without any clock ("grab" mode) | No `R_SET_TIME`: the receiver stays not set and sends no beacons; nodes record on their own clock (µs since boot, `TIME_SYNCED` clear). No new command; the default after boot, back to it by `R_REBOOT` |

**Decided 2026-12-28 (R6):**

| # | Question | Decision |
| --- | --- | --- |
| RP-13 | When GPS time is good enough for the clock | The receiver checks it: `R_SET_TIME` modes 0 and 1 carry NAV-PVT `fixType`, `numSV`, `tAcc`, the `validDate`, `validTime`, `fullyResolved` and `gnssFixOK` flags, and NAV-TIMEUTC `validUTC`. Graded good (≥ 6 satellites, `tAcc` ≤ 1 µs) or usable (≥ 4, ≤ 10 µs), both needing all flags and a 3D fix. First step only after `M` (10) good samples in a row (`GPS_NOT_READY` otherwise); not usable samples are never applied and count as GPS lost; leaving GPS lost needs `M` good again. Starting values, set in R6 (section 7) |
| RP-14 | Locking 4 nodes, and starting them together | Each node locks on its own link; the receiver reads every ready node's `GET_TIME` every 2 s and reports `sync_state` per node (`R_GET_STATUS` node entry, `R_NODE_STATE`). `REC_START_ALL` to 0xFF starts every ready node or none: without `allow_unsynced`, the receiver checks with a fresh `GET_TIME` that all are locked, else sends nothing and answers `NOT_ALL_SYNCED` for each (section 4.3). `R_NODE_STATE` grows by one byte, so `relay_protocol_version` 2 |

**Decided 2026-12-30 (R7):**

| # | Question | Decision |
| --- | --- | --- |
| RP-15 | Seeing a start-all that split, and starts without the receiver clock | `R_START_RESULT` (section 5.1) after each `REC_START_ALL` to 0xFF, and the last one in `R_GET_STATUS`, so SISMO_web can show which nodes started and which refused. Another `REC_START_ALL` to 0xFF before it is answered `RELAY_FULL` once with `addr` 0xFF, and has no result. While the receiver clock is not set, `REC_START_ALL` to 0xFF is answered `NO_CLOCK` for each node, except a start now with `allow_unsynced` (RP-12): a node may still hold a lock from an earlier receiver boot. `relay_protocol_version` 3 |

**Closed (RP-14, decided by Denis 2026-12-30):** a node in the node list (RP-4) that is not
connected does not stop `REC_START_ALL`; the session starts on the ready nodes and SISMO_web
alerts the user about the missing node, nothing more (section 4.3).

**Node protocol changes needed (to propose in SISMO_node, with node step 9):** a way for the
receiver to tell the nodes to drop their sync after a step (`epoch` in `SYNC_BEACON`, section 7),
and the changes decided in `timesync.md` (TS-3, TS-4): `event_counter`, `flags` and `boot_id` in
`SYNC_BEACON`, `allow_unsynced` in `REC_START` and `REC_START_ALL`, the `SYNC_DEGRADED` block flag.
The relay decisions themselves need no node change.

## 11. Host side (for R4)

- `sismo_dl.py` gets a receiver mode: it wraps each request in an envelope for the chosen node,
  and unwraps by `addr`, so every existing command and the download work through the receiver
  unchanged. Proposed: `--receiver [--node <node_id>]`.
- The SISMO_web backend reads the same port: preview events by `addr` (via the node's wheel),
  `R_NODE_STATE` for which sensors are present, and `R_SET_TIME` from GPS: mode 1 samples once a
  second from boot, with the NAV-PVT and NAV-TIMEUTC quality fields (RP-13), and the first step
  (mode 0) once `gps_good_run` reaches `M`.
