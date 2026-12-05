project(GpsUartModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(GpsUartModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(GpsUartModuleTests PRIVATE ${DOCTESTINC} ${PROJECT_SOURCE_DIR}/../private)

add_test(NAME GpsUartModuleTests COMMAND GpsUartModuleTests)

target_link_libraries(GpsUartModuleTests PUBLIC
    gps-uart-module
    gps-module
    TactilityKernel
    freertos_kernel
)
