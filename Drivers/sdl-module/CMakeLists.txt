cmake_minimum_required(VERSION 3.20)

# SDL is only available on POSIX targets
if (NOT DEFINED ENV{ESP_IDF_VERSION})

    include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

    file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

    tactility_add_module(sdl-module
        SRCS ${SOURCE_FILES}
        INCLUDE_DIRS include/
        REQUIRES TactilityKernel SDL2-static
    )

    # Only the headers: platform-posix is an object library that the executable links itself
    target_include_directories(sdl-module PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../Platforms/platform-posix/include)

endif ()
