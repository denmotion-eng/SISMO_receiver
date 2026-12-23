# SISMO receiver

Firmware for the SISMO receiver: a Seeed XIAO nRF52840 plugged into the ZUBoard over USB. It is
the Bluetooth LE central of the 4 SISMO sensor nodes and relays their commands, live preview and
downloads to the ZUBoard or a PC.

Status: plan drafted, no code yet. See [docs/handoff.md](docs/handoff.md).

- Node firmware and protocol: [SISMO_node](https://github.com/denmotion-eng/SISMO_node).
- Toolchain: nRF Connect SDK v3.4.3, board `xiao_ble`.
