cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

tactility_add_module(app-posix-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    PRIV_INCLUDE_DIRS private/
    REQUIRES TactilityKernel app-module service-module
    PRIV_REQUIRES ${CMAKE_DL_LIBS}
    # The libc overrides in source/stdio_wrap*.cpp replace libc's own by name and are never referenced
    # directly, and app-module's io.cpp calls back into their __real_read/__real_write/__real_close
    WHOLE_ARCHIVE
)

# app-module calls functions that this module implements, such as app_resources_lock().
# Static libraries can depend on each other: CMake repeats them on the link line.
target_link_libraries(app-module INTERFACE app-posix-module)

# Baked in at compile time, mirroring ESP32's CONFIG_IDF_TARGET - names the installed-app binary
# (e.g. "bin/linux-x86_64/app.so") this Tactility process's own OS and architecture can dlopen(), letting one
# .app package bundle a variant per posix platform, same as one .app bundles a .elf per chip.
tactility_get_posix_platform(POSIX_PLATFORM)
target_compile_definitions(app-posix-module PRIVATE "TACTILITY_POSIX_PLATFORM=\"${POSIX_PLATFORM}\"")
