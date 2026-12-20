cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# The MeshCore library, without its Arduino dependencies: compat/ provides the parts of Arduino and its Crypto library that it uses
# Its Ed25519 sources are compiled in crypt-module
set(MESHCORE_DIR "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/MeshCore")
set(MESHCORE_SOURCES
    "${MESHCORE_DIR}/src/Dispatcher.cpp"
    "${MESHCORE_DIR}/src/Identity.cpp"
    "${MESHCORE_DIR}/src/Mesh.cpp"
    "${MESHCORE_DIR}/src/Packet.cpp"
    "${MESHCORE_DIR}/src/Utils.cpp"
    "${MESHCORE_DIR}/src/helpers/AdvertDataHelpers.cpp"
    "${MESHCORE_DIR}/src/helpers/StaticPoolPacketManager.cpp"
)

tactility_add_module(mesh-meshcore-module
    SRCS ${SOURCE_FILES} ${MESHCORE_SOURCES}
    PRIV_INCLUDE_DIRS private/ compat/ "${MESHCORE_DIR}/src" "${MESHCORE_DIR}/lib/ed25519"
    INCLUDE_DIRS include/
    REQUIRES TactilityKernel mesh-module crypt-module mbedtls
)

# Third party code is compiled as it is
set_source_files_properties(${MESHCORE_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
# The headers of the MeshCore library initialize members out of order
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/source/meshcore_backend.cpp" PROPERTIES COMPILE_OPTIONS "-Wno-reorder")
