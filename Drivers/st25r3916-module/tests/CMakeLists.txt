project(St25r3916ModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(St25r3916ModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(St25r3916ModuleTests PRIVATE ${DOCTESTINC} ${PROJECT_SOURCE_DIR}/../private)

add_test(NAME St25r3916ModuleTests COMMAND St25r3916ModuleTests)

target_link_libraries(St25r3916ModuleTests PUBLIC
    st25r3916-module
    TactilityKernel
    platform-posix
    freertos_kernel
)
