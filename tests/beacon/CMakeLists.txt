# SYNC_BEACON ztest suite (step R6, sync method D): controller to local
# clock mapping, the 20-byte payload, the beacon schedule
# (src/timesync/beacon.c).
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_beacon LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE ${APP_SRC}/timesync ${APP_SRC}/common)

target_sources(app PRIVATE
    src/test_beacon.c
    ${APP_SRC}/timesync/beacon.c
)
