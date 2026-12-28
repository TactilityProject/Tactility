project(PlatformPosixTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(PlatformPosixTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(PlatformPosixTests PRIVATE ${DOCTESTINC})

add_test(NAME PlatformPosixTests COMMAND PlatformPosixTests)

target_link_libraries(PlatformPosixTests PUBLIC
    TactilityKernel
    platform-posix
)
