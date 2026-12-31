# SISMO receiver firmware: application build (XIAO nRF52840, board xiao_ble).
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver LANGUAGES C)

target_include_directories(app PRIVATE
    src/common
    src/protocol
    src/central
    src/relay
    src/timesync
)

target_sources(app PRIVATE
    src/main.c
    src/common/heartbeat.c
    src/common/heartbeat_pattern.c
    src/protocol/proto_frame.c
    src/protocol/node_version.c
    src/central/node_name.c
    src/central/node_table.c
    src/central/pair_policy.c
    src/central/anchor.c
    src/central/central.c
    src/relay/relay_core.c
    src/relay/relay.c
    src/relay/relay_usb.c
    src/relay/usb_device.c
    src/timesync/rclock.c
    src/timesync/timesync.c
    src/timesync/beacon.c
)

# Bench sync pulse (TS-6), pulse.conf only.
target_sources_ifdef(CONFIG_SISMO_SYNC_PULSE app PRIVATE
    src/timesync/sync_pulse.c)

# SISMO copy of the USB CDC ACM class (Apache-2.0, from Zephyr, through
# SISMO_node); it uses the stack's private usbd_msg.h like the upstream
# class does.
if(CONFIG_SISMO_CDC_ACM)
    target_sources(app PRIVATE src/relay/sismo_cdc_acm.c)
    target_include_directories(app PRIVATE
        ${ZEPHYR_BASE}/subsys/usb/device_next)
endif()
