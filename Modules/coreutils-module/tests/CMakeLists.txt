project(CoreutilsModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(CoreutilsModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(CoreutilsModuleTests PRIVATE
    ${DOCTESTINC}
    ${PROJECT_SOURCE_DIR}/../private
)

add_test(NAME CoreutilsModuleTests COMMAND CoreutilsModuleTests)

target_link_libraries(CoreutilsModuleTests PUBLIC
    TactilityKernel
    platform-posix
    app-module
    app-posix-module
    coreutils-module
)
