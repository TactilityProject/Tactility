cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# nanopb from its git submodule. The SDK release copies its headers into include/.
set(NANOPB_DIR "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/nanopb")

tactility_add_module(nanopb-module
    SRCS ${SOURCE_FILES} "${NANOPB_DIR}/pb_common.c" "${NANOPB_DIR}/pb_decode.c" "${NANOPB_DIR}/pb_encode.c"
    INCLUDE_DIRS include/ "${NANOPB_DIR}"
    REQUIRES TactilityKernel
)
