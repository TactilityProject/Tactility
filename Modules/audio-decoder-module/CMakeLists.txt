cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# include/tactility/esp_audio_simple_dec.h and esp_audio_types.h are vendored verbatim from
# espressif__esp_audio_codec so apps can include this module's header alone; symbols resolve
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
        file(SHA256 "${codec_dir}/include/${header}" library_hash)
        file(SHA256 "${header_copy}" copy_hash)
        if (NOT library_hash STREQUAL copy_hash)
            message(FATAL_ERROR "${header_copy} differs from the one of esp_audio_codec. Replace it with ${codec_dir}/include/${header}")
        endif ()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${codec_dir}/include/${header}" "${header_copy}")
    endforeach ()
endif ()
