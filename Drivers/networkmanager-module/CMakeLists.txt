cmake_minimum_required(VERSION 3.20)

# NetworkManager only exists on Linux hosts
if (NOT DEFINED ENV{ESP_IDF_VERSION})

    include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

    find_package(PkgConfig REQUIRED)
    pkg_check_modules(DBUS REQUIRED IMPORTED_TARGET dbus-1)

    file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

    tactility_add_module(networkmanager-module
        SRCS ${SOURCE_FILES}
        INCLUDE_DIRS include/
        REQUIRES TactilityKernel PkgConfig::DBUS
    )

    # Only the headers: platform-posix is an object library that the executable links itself
    target_include_directories(networkmanager-module PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../Platforms/platform-posix/include)

endif ()
