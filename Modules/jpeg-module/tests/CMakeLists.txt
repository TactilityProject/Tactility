project(JpegModuleTests)

enable_language(C CXX ASM)

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/source/*.cpp)
add_executable(JpegModuleTests EXCLUDE_FROM_ALL ${TEST_SOURCES})

target_include_directories(JpegModuleTests PRIVATE ${DOCTESTINC})

target_compile_definitions(JpegModuleTests PRIVATE
    "JPEG_TEST_DATA=\"${PROJECT_SOURCE_DIR}/data\""
)

add_test(NAME JpegModuleTests COMMAND JpegModuleTests)

target_link_libraries(JpegModuleTests PUBLIC
    jpeg-module
    graphics-module
    TactilityKernel
    freertos_kernel
)
