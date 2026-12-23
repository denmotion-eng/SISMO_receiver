# SISMO receiver

Firmware for the SISMO receiver: a Seeed XIAO nRF52840 plugged into the ZUBoard over USB. It is
the Bluetooth LE central of the 4 SISMO sensor nodes and relays their commands, live preview and
downloads to the ZUBoard or a PC.

Status: step R3 (BLE central of one node: connect, link set-up, GET_VERSION, preview counted,
reconnect). Relay protocol approved: [docs/relay_protocol.md](docs/relay_protocol.md). Plan in
[docs/handoff.md](docs/handoff.md).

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

Bootloader on our board (`INFO_UF2.TXT`): UF2 Bootloader 0.6.1, SoftDevice S140 7.3.0, which
matches the board's flash layout (application at 0x27000).

Do not erase the chip over SWD: it would remove the UF2 bootloader.

## USB and log

The firmware enumerates as one CDC-ACM serial port, VID/PID **0x2fe3 / 0x0005**, product
"SISMO receiver" (Zephyr test VID, development only; the node uses 0x0004). The log is on that
port (any baud rate). The log thread waits 4 s after boot before printing, so a terminal opened
right after reset still sees the banner.

The green LED flashes 100 ms once per second (heartbeat).

## Host tests (WSL, native_sim)

```bash
export ZEPHYR_BASE=~/ncs/v3.4.3/zephyr
cd ~/ncs/v3.4.3
nrfutil sdk-manager toolchain launch --ncs-version v3.4.3 --install-dir ~/ncs -- \
    west twister -T /mnt/c/git/SISMO_receiver/tests -p native_sim/native/64 \
    -O ~/sismo-receiver-twister-out --inline-logs
```
