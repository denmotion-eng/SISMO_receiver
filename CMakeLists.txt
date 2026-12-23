# SISMO receiver firmware: application build (XIAO nRF52840, board xiao_ble).
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver LANGUAGES C)

target_include_directories(app PRIVATE
    src/common
)

target_sources(app PRIVATE
    src/main.c
    src/common/heartbeat.c
    src/common/heartbeat_pattern.c
)
