cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

list(APPEND REQUIRES_LIST
    TactilityKernel
    graphics-module
)

if (DEFINED ENV{ESP_IDF_VERSION})
    # Chips with a hardware JPEG codec
    if (IDF_TARGET STREQUAL "esp32p4" OR IDF_TARGET STREQUAL "esp32s31")
        list(APPEND REQUIRES_LIST esp_driver_jpeg)
    endif ()
endif ()

tactility_add_module(jpeg-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    REQUIRES ${REQUIRES_LIST}
)
