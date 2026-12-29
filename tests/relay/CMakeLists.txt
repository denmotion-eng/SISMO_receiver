# Relay ztest suite (step R4): envelope parse and encode, routing rules,
# requests in flight, download tracker, receiver payloads (relay_core.c).
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_relay LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE
    ${APP_SRC}/common
    ${APP_SRC}/protocol
    ${APP_SRC}/relay
    ${APP_SRC}/timesync
)

target_sources(app PRIVATE
    src/test_relay.c
    ${APP_SRC}/protocol/proto_frame.c
    ${APP_SRC}/relay/relay_core.c
)
