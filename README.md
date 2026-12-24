# SISMO receiver

Firmware for the SISMO receiver: a Seeed XIAO nRF52840 plugged into the ZUBoard over USB. It is
the Bluetooth LE central of the 4 SISMO sensor nodes and relays their commands, live preview and
downloads to the ZUBoard or a PC.

Status: step R5 (up to 4 nodes: node table with wheels, node list in settings, scanning and
reconnects, connection intervals for downloads; tested with one node so far). Relay protocol approved:
[docs/relay_protocol.md](docs/relay_protocol.md). Plan in [docs/handoff.md](docs/handoff.md).

- Node firmware and protocol: [SISMO_node](https://github.com/denmotion-eng/SISMO_node).
- Toolchain: nRF Connect SDK v3.4.3, board `xiao_ble`.

## SDK version (pinned)

Same as the node: nRF Connect SDK **v3.4.3**, Windows in `C:\ncs`, WSL Ubuntu-24.04 in `~/ncs`
(host tests only).

## Build for the XIAO nRF52840 (Windows)

From VS Code: nRF Connect > Add build configuration, board target `xiao_ble`, sysbuild enabled.

From a shell (`nrfutil-sdk-manager` is bundled with nRF Connect for VS Code):

```powershell
$env:ZEPHYR_BASE = "C:\ncs\v3.4.3\zephyr"
nrfutil sdk-manager toolchain launch --ncs-version v3.4.3 --install-dir C:\ncs --chdir C:\ncs\v3.4.3 -- `
    west build --sysbuild -p always -b xiao_ble -d C:\git\SISMO_receiver\build C:\git\SISMO_receiver
```

Output: `build/SISMO_receiver/zephyr/zephyr.uf2` (application at 0x27000, after the SoftDevice
area kept by the Seeed UF2 bootloader).

## Flash (UF2)

1. Double-tap the reset button: a USB drive `XIAO-SENSE` appears (the name and Board-ID say
   "Sense" on the plain board too; one bootloader for both). Its files (`CURRENT.UF2`,
   `INDEX.HTM`, `INFO_UF2.TXT`) are virtual: leave them.
2. Copy `build/SISMO_receiver/zephyr/zephyr.uf2` onto it. The board reboots into the firmware
   and the drive disappears.

Once the firmware runs, the host can open the drive without touching the board:
`uv run tools/sismo_dl.py receiver --uf2` in SISMO_node (`R_ENTER_UF2`). Check that the copy
finishes without an error: an unfinished copy leaves the board hung until a double-tap.

Bootloader on our board (`INFO_UF2.TXT`): UF2 Bootloader 0.6.1, SoftDevice S140 7.3.0, which
matches the board's flash layout (application at 0x27000).

Do not erase the chip over SWD: it would remove the UF2 bootloader.

## USB and log

The firmware enumerates as one USB device with two CDC-ACM serial ports, VID/PID
**0x2fe3 / 0x0005**, product "SISMO receiver" (Zephyr test VID, development only; the node
uses 0x0004):

| Interface | Port | Use |
| --- | --- | --- |
| 0 | "SISMO relay" | Relay protocol ([docs/relay_protocol.md](docs/relay_protocol.md)), COBS frames |
| 2 | "SISMO log" | Text log, any terminal, any baud rate |

On Windows the relay port is the receiver port with no `x.N` location in pyserial (COM10 on
the bench) and the log port shows `x.2` (COM11). On Linux: `/dev/serial/by-id/...-if00` and
`-if02`. The log thread waits 4 s after boot before printing, so a terminal opened right after
reset still sees the banner. With no terminal open, the log drops.

PC tool (in SISMO_node, `tools/sismo_dl.py`):

```powershell
uv run tools/sismo_dl.py receiver                    # receiver version, status, nodes
uv run tools/sismo_dl.py --receiver info             # any node command through it
uv run tools/sismo_dl.py --receiver --node 1 preview --seconds 60
uv run tools/sismo_dl.py --receiver download 6
uv run tools/sismo_dl.py receiver --scan 5          # SISMO nodes in range (not connected ones)
uv run tools/sismo_dl.py receiver --set-nodes "1,2,3,4"   # nodes it connects to ("" = any)
uv run tools/sismo_dl.py receiver --nodes
uv run tools/sismo_dl.py receiver --reboot | --uf2
```

The green LED flashes 100 ms once per second (heartbeat).

## Host tests (WSL, native_sim)

```bash
export ZEPHYR_BASE=~/ncs/v3.4.3/zephyr
cd ~/ncs/v3.4.3
nrfutil sdk-manager toolchain launch --ncs-version v3.4.3 --install-dir ~/ncs -- \
    west twister -T /mnt/c/git/SISMO_receiver/tests -p native_sim/native/64 \
    -O ~/sismo-receiver-twister-out --inline-logs
```
