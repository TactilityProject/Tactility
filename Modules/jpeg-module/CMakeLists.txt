cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

set(JPEG_ENHANCED_PIPELINE OFF)
if (DEFINED ENV{ESP_IDF_VERSION})
    # Chips with a hardware JPEG codec and PPA SRM support
    if (IDF_TARGET STREQUAL "esp32p4" OR IDF_TARGET STREQUAL "esp32s31")
        set(JPEG_ENHANCED_PIPELINE ON)
    endif()
endif()

if (NOT JPEG_ENHANCED_PIPELINE)
    # The enhanced pipeline is ESP32-P4/S31-only; host and other chip builds use the
    # software decoder and must not compile these ESP-IDF/PPA specific sources.
    list(FILTER SOURCE_FILES EXCLUDE REGEX "[/\\\\]source[/\\\\]enhanced[/\\\\]")
endif()

list(APPEND REQUIRES_LIST
    TactilityKernel
    graphics-module
)

list(APPEND PRIV_REQUIRES_LIST)
set(PRIV_INCLUDE_DIRS_LIST)
if (JPEG_ENHANCED_PIPELINE)
    list(APPEND REQUIRES_LIST esp_driver_jpeg)
    list(APPEND PRIV_REQUIRES_LIST
        esp_driver_ppa
        esp_driver_dma
        esp_hal_jpeg
        hal
        esp_mm
        esp_hw_support
        esp_pm
        driver
    )
    list(APPEND PRIV_INCLUDE_DIRS_LIST source/enhanced)
endif ()

tactility_add_module(jpeg-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    PRIV_INCLUDE_DIRS ${PRIV_INCLUDE_DIRS_LIST}
    REQUIRES ${REQUIRES_LIST}
    PRIV_REQUIRES ${PRIV_REQUIRES_LIST}
)

if (JPEG_ENHANCED_PIPELINE)
    # jpeg_decode_enhanced and ppa_srm_fast use internal headers of the JPEG and PPA drivers.
    tactility_get_module_name("jpeg-module" MODULE_NAME)
    target_include_directories(${MODULE_NAME} PRIVATE
        "$ENV{IDF_PATH}/components/esp_driver_jpeg"
        "$ENV{IDF_PATH}/components/esp_driver_jpeg/private"
        "$ENV{IDF_PATH}/components/esp_driver_ppa/src"
    )
endif ()
