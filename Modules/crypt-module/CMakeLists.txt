cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# https://github.com/orlp/ed25519, as included in the MeshCore library
set(ED25519_DIR "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/MeshCore/lib/ed25519")
file(GLOB ED25519_SOURCES "${ED25519_DIR}/*.c")
list(FILTER ED25519_SOURCES EXCLUDE REGEX ".*/seed\\.c$")

list(APPEND REQUIRES_LIST
    TactilityKernel
    mbedtls
)

if (DEFINED ENV{ESP_IDF_VERSION})
    list(APPEND REQUIRES_LIST
        nvs_flash
        esp_hw_support
        esp_rom
    )
endif ()

tactility_add_module(crypt-module
    SRCS ${SOURCE_FILES} ${ED25519_SOURCES}
    PRIV_INCLUDE_DIRS "${ED25519_DIR}"
    INCLUDE_DIRS include/
    REQUIRES ${REQUIRES_LIST}
)

# Third party code is compiled as it is
set_source_files_properties(${ED25519_SOURCES} PROPERTIES COMPILE_OPTIONS "-w" COMPILE_DEFINITIONS "ED25519_NO_SEED")

if (NOT DEFINED ENV{ESP_IDF_VERSION})
    target_include_directories(crypt-module PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/mbedtls/tf-psa-crypto/drivers/builtin/include")
endif ()
