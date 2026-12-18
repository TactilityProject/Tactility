project(MockDriversModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(MockDriversModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(MockDriversModuleTests PRIVATE ${DOCTESTINC})

add_test(NAME MockDriversModuleTests COMMAND MockDriversModuleTests)

target_link_libraries(MockDriversModuleTests PUBLIC
    mock-drivers-module
    TactilityKernel
    platform-posix
)
