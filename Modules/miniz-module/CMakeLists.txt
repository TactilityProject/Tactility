cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../../Buildscripts/module.cmake")

file(GLOB_RECURSE SOURCE_FILES "source/*.c*")

# miniz from its git submodule. The SDK release copies its headers into include/.
# miniz_zip.c is left out: include/miniz_export.h disables the archive API's.
set(MINIZ_DIR "${CMAKE_CURRENT_LIST_DIR}/../../Libraries/miniz/miniz")

tactility_add_module(miniz-module
    SRCS ${SOURCE_FILES}
        "${MINIZ_DIR}/miniz.c"
        "${MINIZ_DIR}/miniz_tdef.c"
        "${MINIZ_DIR}/miniz_tinfl.c"
    INCLUDE_DIRS include/ "${MINIZ_DIR}"
    REQUIRES TactilityKernel
)

if (DEFINED ENV{ESP_IDF_VERSION})
    # The ROM has an older miniz, and its linker script defines e.g. tinfl_decompress and mz_crc32
    # on some chips, which overrides a definition with the same name. The functions are renamed
    # here and exported to the apps under their own names (see source/module.cpp).
    set(MINIZ_FUNCTIONS
        mz_adler32 mz_compress mz_compress2 mz_compressBound mz_crc32 mz_deflate mz_deflateBound
        mz_deflateEnd mz_deflateInit mz_deflateInit2 mz_deflateReset mz_error mz_free mz_inflate
        mz_inflateEnd mz_inflateInit mz_inflateInit2 mz_inflateReset mz_uncompress mz_uncompress2
        mz_version
        miniz_def_alloc_func miniz_def_free_func miniz_def_realloc_func
        tdefl_compress tdefl_compress_buffer tdefl_compress_mem_to_heap tdefl_compress_mem_to_mem
        tdefl_compress_mem_to_output tdefl_compressor_alloc tdefl_compressor_free
        tdefl_create_comp_flags_from_zip_params tdefl_get_adler32 tdefl_get_prev_return_status
        tdefl_init tdefl_write_image_to_png_file_in_memory tdefl_write_image_to_png_file_in_memory_ex
        tinfl_decompress tinfl_decompress_mem_to_callback tinfl_decompress_mem_to_heap
        tinfl_decompress_mem_to_mem tinfl_decompressor_alloc tinfl_decompressor_free
    )
    foreach (function ${MINIZ_FUNCTIONS})
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "${function}=miniz_module_${function}")
    endforeach ()
    # miniz.c compares mz_ulong with a 32 bit limit, which is always false where mz_ulong is 32 bits
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-type-limits)
endif ()
