cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# json-stream from its git submodule. The SDK release copies its headers into include/.
set(JSON_STREAM_DIR "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/json-stream")

tactility_add_module(json-stream-module
    SRCS ${SOURCE_FILES}
        "${JSON_STREAM_DIR}/source/Error.cpp"
        "${JSON_STREAM_DIR}/source/Reader.cpp"
        "${JSON_STREAM_DIR}/source/json_reader.cpp"
        "${JSON_STREAM_DIR}/source/Writer.cpp"
        "${JSON_STREAM_DIR}/source/json_writer.cpp"
    INCLUDE_DIRS include/ "${JSON_STREAM_DIR}/include" "${JSON_STREAM_DIR}/include-cpp"
    REQUIRES TactilityKernel
)
