cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

list(APPEND REQUIRES_LIST
    TactilityKernel
    graphics-module
)

list(APPEND PRIV_REQUIRES_LIST)

if (DEFINED ENV{ESP_IDF_VERSION})
    # Chips with a hardware JPEG codec
    if (IDF_TARGET STREQUAL "esp32p4" OR IDF_TARGET STREQUAL "esp32s31")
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
    endif ()
endif ()

tactility_add_module(jpeg-module
    SRCS ${SOURCE_FILES}
    INCLUDE_DIRS include/
    PRIV_INCLUDE_DIRS source/enhanced
    REQUIRES ${REQUIRES_LIST}
    PRIV_REQUIRES ${PRIV_REQUIRES_LIST}
)

if (DEFINED ENV{ESP_IDF_VERSION})
    if (IDF_TARGET STREQUAL "esp32p4" OR IDF_TARGET STREQUAL "esp32s31")
        # jpeg_decode_enhanced and ppa_srm_fast use internal headers of the JPEG and PPA drivers.
        tactility_get_module_name("jpeg-module" MODULE_NAME)
        target_include_directories(${MODULE_NAME} PRIVATE
            "$ENV{IDF_PATH}/components/esp_driver_jpeg"
            "$ENV{IDF_PATH}/components/esp_driver_jpeg/private"
            "$ENV{IDF_PATH}/components/esp_driver_ppa/src"
        )
    endif ()
endif ()
