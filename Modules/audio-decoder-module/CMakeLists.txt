cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# include/tactility/esp_audio_simple_dec.h and esp_audio_types.h are copies from
# espressif__esp_audio_codec so apps can include this module's header alone. Only esp_audio_types.h has an
# extra line, the include of stdint.h that its types need. Symbols resolve
# from the firmware's module table at load, like any other kernel/platform export.
# ESP-only: there is no POSIX audio-decoder backend.
set(REQUIRES_LIST TactilityKernel)
if (DEFINED ENV{ESP_IDF_VERSION})
    list(APPEND REQUIRES_LIST espressif__esp_audio_codec)
endif ()

tactility_add_module(audio-decoder-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    REQUIRES ${REQUIRES_LIST}
)

# Apps would pass wrong values to the library when the copies are of another version
if (DEFINED ENV{ESP_IDF_VERSION} AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_get_property(codec_dir espressif__esp_audio_codec COMPONENT_DIR)
    foreach (header simple_dec/esp_audio_simple_dec.h esp_audio_types.h)
        get_filename_component(header_name ${header} NAME)
        set(header_copy "${CMAKE_CURRENT_LIST_DIR}/include/tactility/${header_name}")
        file(READ "${codec_dir}/include/${header}" library_content)
        file(READ "${header_copy}" copy_content)
        if (header_name STREQUAL "esp_audio_types.h")
            string(REPLACE "#pragma once\n\n#include <stdint.h>\n" "#pragma once\n" copy_content "${copy_content}")
        endif ()
        if (NOT "${library_content}" STREQUAL "${copy_content}")
            message(FATAL_ERROR "${header_copy} differs from the one of esp_audio_codec. Replace it with ${codec_dir}/include/${header}, and keep the include of stdint.h in esp_audio_types.h")
        endif ()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${codec_dir}/include/${header}" "${header_copy}")
    endforeach ()
endif ()
