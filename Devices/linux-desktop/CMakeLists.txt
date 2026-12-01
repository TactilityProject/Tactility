cmake_minimum_required(VERSION 3.20)

if (NOT DEFINED ENV{ESP_IDF_VERSION})

    file(GLOB_RECURSE SOURCES "Source/*.c*")
    file(GLOB_RECURSE HEADERS "Source/*.h*")

    add_library(linux-desktop OBJECT)

    target_sources(linux-desktop
        PRIVATE ${SOURCES}
        PUBLIC ${HEADERS}
    )

    # DeviceMain.h is included by Tactility's Main.cpp
    target_include_directories(linux-desktop PUBLIC Source)

    # The kernel's DRM API: the kernel headers have it in drm/, libdrm in libdrm/
    find_path(DRM_INCLUDE_DIR drm_mode.h PATH_SUFFIXES drm libdrm REQUIRED)
    # platform-posix is an object library that the executable links itself, so only its headers
    target_include_directories(linux-desktop PRIVATE ${DRM_INCLUDE_DIR} ${CMAKE_CURRENT_LIST_DIR}/../../Platforms/platform-posix/include)

    target_link_libraries(linux-desktop
        PRIVATE TactilityKernel
        PRIVATE lvgl-module
        PRIVATE sdl-module
        PRIVATE SDL2-static
    )

endif()
