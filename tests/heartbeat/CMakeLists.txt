# Heartbeat pattern ztest suite (step R1): proves the host test toolchain
# works and that application sources build on native_sim.
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_heartbeat LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE ${APP_SRC}/common)

target_sources(app PRIVATE
    src/test_heartbeat.c
    ${APP_SRC}/common/heartbeat_pattern.c
)
