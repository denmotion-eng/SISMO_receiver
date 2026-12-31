# Bonding policy ztest suite (step R8): link-end actions, back-off,
# node_id last seen (src/central/pair_policy.c).
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_pair_policy LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE ${APP_SRC}/central)

target_sources(app PRIVATE
    src/test_pair_policy.c
    ${APP_SRC}/central/pair_policy.c
)
