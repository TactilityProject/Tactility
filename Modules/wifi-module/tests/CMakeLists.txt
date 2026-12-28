project(WifiModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(WifiModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(WifiModuleTests PRIVATE
    ${DOCTESTINC}
    ${PROJECT_SOURCE_DIR}/../private
)

add_test(NAME WifiModuleTests COMMAND WifiModuleTests)

target_link_libraries(WifiModuleTests PUBLIC
    TactilityKernel
    platform-posix
    service-module
    wifi-module
    crypt-module
)
