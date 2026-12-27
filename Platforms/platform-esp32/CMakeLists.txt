cmake_minimum_required(VERSION 3.20)

file(GLOB_RECURSE SOURCES "source/*.c**")

set(PRIV_REQUIRES_LIST TactilityFreeRtos esp_mm esp_hw_support)
if ("${IDF_TARGET}" STREQUAL "esp32s3" OR "${IDF_TARGET}" STREQUAL "esp32p4" OR "${IDF_TARGET}" STREQUAL "esp32s31")
    list(APPEND PRIV_REQUIRES_LIST esp_tinyusb esp_hal_usb)
endif ()

if ("${IDF_TARGET}" STREQUAL "esp32p4" OR "${IDF_TARGET}" STREQUAL "esp32s31")
    list(APPEND PRIV_REQUIRES_LIST esp_driver_ppa)
endif ()

idf_component_register(
    SRCS ${SOURCES}
    INCLUDE_DIRS "include/"
    PRIV_INCLUDE_DIRS "private/"
    REQUIRES TactilityKernel driver esp_adc esp_driver_i2c esp_driver_i2s esp_driver_ledc esp_driver_uart esp_lcd vfs fatfs nvs_flash app_update spi_flash esp_wifi esp_netif esp_event
    PRIV_REQUIRES ${PRIV_REQUIRES_LIST}
)

if (DEFINED ENV{ESP_IDF_VERSION})
    GET_PROPERTY_FILE_CONTENT("${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig" sdkconfig_text)
    GET_PROPERTY_VALUE(sdkconfig_text "CONFIG_ESP_HOSTED_ENABLED" esp_host_enabled "n")
    if (esp_host_enabled STREQUAL "y")
        idf_component_optional_requires(PRIVATE espressif__esp_hosted)
    endif ()
endif ()

idf_component_optional_requires(PRIVATE bt usb espressif__usb_host_msc)
if ("${IDF_TARGET}" STREQUAL "esp32s3" OR "${IDF_TARGET}" STREQUAL "esp32p4" OR "${IDF_TARGET}" STREQUAL "esp32s31")
    idf_component_optional_requires(PRIVATE espressif__usb_host_uac)
endif ()

if ("${IDF_TARGET}" STREQUAL "esp32p4" OR "${IDF_TARGET}" STREQUAL "esp32s31")
    # TinyUSB gets tinyusb-config/tusb_config.h, which wraps the one of esp_tinyusb
    idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
    target_include_directories(${tusb_lib} BEFORE PRIVATE "tinyusb-config")
endif ()

if ("${IDF_TARGET}" STREQUAL "esp32p4")
    # Force-links esp32p4_libc_compat.c's __issignalingf() shim - nothing references it until
    # espressif__esp_ipa is scanned much later in link order, by which point this archive is
    # already passed over.
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,-u,__issignalingf")
endif ()
