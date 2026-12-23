project(NfcModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(NfcModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(NfcModuleTests PRIVATE ${DOCTESTINC})

add_test(NAME NfcModuleTests COMMAND NfcModuleTests)

target_link_libraries(NfcModuleTests PUBLIC
    nfc-module
    TactilityKernel
    platform-posix
    freertos_kernel
)
