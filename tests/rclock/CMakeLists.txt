# Receiver clock ztest suite (step R6): model, GPS quality gate, lower
# envelope, acquire, lock and track loop, hold, GPS lost, R_SET_TIME rules
# (src/timesync/rclock.c), with simulated GPS samples.
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_rclock LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE ${APP_SRC}/timesync)

target_sources(app PRIVATE
    src/test_rclock.c
    ${APP_SRC}/timesync/rclock.c
)
