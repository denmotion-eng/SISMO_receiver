# Node table ztest suite (step R5): node list, duplicates, seen-per-scan,
# interval policy (src/central/node_table.c).
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_node_table LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE ${APP_SRC}/central ${APP_SRC}/protocol)

target_sources(app PRIVATE
    src/test_node_table.c
    ${APP_SRC}/central/node_table.c
)
