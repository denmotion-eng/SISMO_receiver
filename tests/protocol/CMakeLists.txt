# Protocol ztest suite: frame, CRC and COBS (copied from the node), the
# relay protocol examples, the node name parser and the GET_VERSION decoder.
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sismo_receiver_test_protocol LANGUAGES C)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

target_include_directories(app PRIVATE
    ${APP_SRC}/common
    ${APP_SRC}/protocol
    ${APP_SRC}/central
)

target_sources(app PRIVATE
    src/test_frame.c
    src/test_node.c
    ${APP_SRC}/protocol/proto_frame.c
    ${APP_SRC}/protocol/node_version.c
    ${APP_SRC}/central/node_name.c
)
