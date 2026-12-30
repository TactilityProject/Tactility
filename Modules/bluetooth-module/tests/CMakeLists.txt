project(BluetoothModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(BluetoothModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(BluetoothModuleTests PRIVATE
    ${DOCTESTINC}
    ${PROJECT_SOURCE_DIR}/../private
)

add_test(NAME BluetoothModuleTests COMMAND BluetoothModuleTests)

target_link_libraries(BluetoothModuleTests PUBLIC
    TactilityKernel
    platform-posix
    service-module
    bluetooth-module
)
