project(PlatformEsp32Tests)

enable_language(C CXX ASM)

# The parts of the ESP32 platform that don't depend on ESP-IDF
file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(PlatformEsp32Tests EXCLUDE_FROM_ALL
    ${TEST_SOURCES}
    ${PROJECT_SOURCE_DIR}/../source/drivers/bluetooth/ble_gatt_client.cpp
)

target_include_directories(PlatformEsp32Tests PRIVATE ${DOCTESTINC} ${PROJECT_SOURCE_DIR}/../private)

add_test(NAME PlatformEsp32Tests COMMAND PlatformEsp32Tests)

target_link_libraries(PlatformEsp32Tests PUBLIC
    TactilityKernel
    platform-posix
)
