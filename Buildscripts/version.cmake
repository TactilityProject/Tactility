# Sets TACTILITY_VERSION, the version of the build.
# CI writes the version that it derived from the branch to build-version.txt (see Buildscripts/ci-version.py).
# Without it, the build is a local build, a snapshot of the version in version.txt. Buildscripts/build_version.py has the same rule.
# Normalized paths: ESP-IDF adds version.txt to CMAKE_CONFIGURE_DEPENDS too, and ninja refuses two spellings of one file
get_filename_component(VERSION_FILE "${CMAKE_CURRENT_LIST_DIR}/../version.txt" ABSOLUTE)
get_filename_component(BUILD_VERSION_FILE "${CMAKE_CURRENT_LIST_DIR}/../build-version.txt" ABSOLUTE)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VERSION_FILE}")
if (EXISTS "${BUILD_VERSION_FILE}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BUILD_VERSION_FILE}")
    file(READ "${BUILD_VERSION_FILE}" TACTILITY_VERSION)
    string(STRIP "${TACTILITY_VERSION}" TACTILITY_VERSION)
else ()
    file(READ "${VERSION_FILE}" TACTILITY_VERSION)
    string(STRIP "${TACTILITY_VERSION}" TACTILITY_VERSION)
    set(TACTILITY_VERSION "${TACTILITY_VERSION}-snapshot")
endif ()
