project(Pn532ModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(Pn532ModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(Pn532ModuleTests PRIVATE ${DOCTESTINC} ${PROJECT_SOURCE_DIR}/../private)

add_test(NAME Pn532ModuleTests COMMAND Pn532ModuleTests)

target_link_libraries(Pn532ModuleTests PUBLIC
    pn532-module
    TactilityKernel
    platform-posix
    freertos_kernel
)
