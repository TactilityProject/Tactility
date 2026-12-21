project(MeshMeshtasticModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(MeshMeshtasticModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES} ${PROJECT_SOURCE_DIR}/../../mesh-module/tests/source/fixed_random.cpp)

target_include_directories(MeshMeshtasticModuleTests PRIVATE
    ${DOCTESTINC}
    ${PROJECT_SOURCE_DIR}/../private
    ${PROJECT_SOURCE_DIR}/../generated
    ${PROJECT_SOURCE_DIR}/../../mesh-module/private
)

add_test(NAME MeshMeshtasticModuleTests COMMAND MeshMeshtasticModuleTests)

target_link_libraries(MeshMeshtasticModuleTests PUBLIC
    mesh-meshtastic-module
    TactilityKernel
    platform-posix
    service-module
    mock-drivers-module
)
