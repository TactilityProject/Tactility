project(MeshMeshCoreModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(MeshMeshCoreModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES} ${PROJECT_SOURCE_DIR}/../../mesh-module/tests/source/fixed_random.cpp)

target_include_directories(MeshMeshCoreModuleTests PRIVATE
    ${DOCTESTINC}
    ${PROJECT_SOURCE_DIR}/../private
    ${PROJECT_SOURCE_DIR}/../../mesh-module/private
    ${PROJECT_SOURCE_DIR}/../compat
    ${PROJECT_SOURCE_DIR}/../../../Libraries/MeshCore/src
    ${PROJECT_SOURCE_DIR}/../../../Libraries/MeshCore/lib/ed25519
)

add_test(NAME MeshMeshCoreModuleTests COMMAND MeshMeshCoreModuleTests)

target_link_libraries(MeshMeshCoreModuleTests PUBLIC
    mesh-meshcore-module
    TactilityKernel
    platform-posix
    service-module
    mock-drivers-module
)
