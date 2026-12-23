# SISMO receiver

Firmware for the SISMO receiver: a Seeed XIAO nRF52840 on the ZUBoard over USB, BLE central of
the 4 SISMO sensor nodes (Zephyr / nRF Connect SDK v3.4.3).

Project brief (context, hardware, requirements, plan, open questions): @docs/handoff.md

- Board target: `xiao_ble` (nRF52840, Adafruit UF2 bootloader). Denis flashes `zephyr.uf2` over UF2.
- Host tests: Zephyr ztest on `native_sim`.
- The node firmware and its protocol are in `C:\git\SISMO_node` (`docs/protocol.md`): the receiver
  follows that protocol; changes to it are proposed there first.
- Coding standard: BARR-C style plus a MISRA-inspired subset.
- Change code only when asked; follow the plan in docs/handoff.md one step at a time and report after each.
