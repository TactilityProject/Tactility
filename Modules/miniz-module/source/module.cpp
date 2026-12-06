// SPDX-License-Identifier: Apache-2.0
#include <miniz_module/module.h>

#include <miniz.h>

extern "C" {

// On ESP32 the functions are compiled with a prefix (see CMakeLists.txt). The symbol names stay
// the same, since DEFINE_MODULE_SYMBOL() stringifies its argument before macro expansion.
static const ModuleSymbol SYMBOLS[] = {
    // miniz.h
    DEFINE_MODULE_SYMBOL(mz_adler32),
    DEFINE_MODULE_SYMBOL(mz_crc32),
    DEFINE_MODULE_SYMBOL(mz_free),
    DEFINE_MODULE_SYMBOL(mz_version),
    DEFINE_MODULE_SYMBOL(mz_error),
    DEFINE_MODULE_SYMBOL(mz_compress),
    DEFINE_MODULE_SYMBOL(mz_compress2),
    DEFINE_MODULE_SYMBOL(mz_compressBound),
    DEFINE_MODULE_SYMBOL(mz_uncompress),
    DEFINE_MODULE_SYMBOL(mz_uncompress2),
    DEFINE_MODULE_SYMBOL(mz_deflateInit),
    DEFINE_MODULE_SYMBOL(mz_deflateInit2),
    DEFINE_MODULE_SYMBOL(mz_deflateReset),
    DEFINE_MODULE_SYMBOL(mz_deflate),
    DEFINE_MODULE_SYMBOL(mz_deflateEnd),
    DEFINE_MODULE_SYMBOL(mz_deflateBound),
    DEFINE_MODULE_SYMBOL(mz_inflateInit),
    DEFINE_MODULE_SYMBOL(mz_inflateInit2),
    DEFINE_MODULE_SYMBOL(mz_inflateReset),
    DEFINE_MODULE_SYMBOL(mz_inflate),
    DEFINE_MODULE_SYMBOL(mz_inflateEnd),
    // miniz_tdef.h
    DEFINE_MODULE_SYMBOL(tdefl_compress_mem_to_heap),
    DEFINE_MODULE_SYMBOL(tdefl_compress_mem_to_mem),
    DEFINE_MODULE_SYMBOL(tdefl_write_image_to_png_file_in_memory_ex),
    DEFINE_MODULE_SYMBOL(tdefl_write_image_to_png_file_in_memory),
    DEFINE_MODULE_SYMBOL(tdefl_compress_mem_to_output),
    DEFINE_MODULE_SYMBOL(tdefl_init),
    DEFINE_MODULE_SYMBOL(tdefl_compress),
    DEFINE_MODULE_SYMBOL(tdefl_compress_buffer),
    DEFINE_MODULE_SYMBOL(tdefl_get_prev_return_status),
    DEFINE_MODULE_SYMBOL(tdefl_get_adler32),
    DEFINE_MODULE_SYMBOL(tdefl_create_comp_flags_from_zip_params),
    DEFINE_MODULE_SYMBOL(tdefl_compressor_alloc),
    DEFINE_MODULE_SYMBOL(tdefl_compressor_free),
    // miniz_tinfl.h
    DEFINE_MODULE_SYMBOL(tinfl_decompress_mem_to_heap),
    DEFINE_MODULE_SYMBOL(tinfl_decompress_mem_to_mem),
    DEFINE_MODULE_SYMBOL(tinfl_decompress_mem_to_callback),
    DEFINE_MODULE_SYMBOL(tinfl_decompressor_alloc),
    DEFINE_MODULE_SYMBOL(tinfl_decompressor_free),
    DEFINE_MODULE_SYMBOL(tinfl_decompress),
    MODULE_SYMBOL_TERMINATOR
};

Module miniz_module = {
    .name = "miniz",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = SYMBOLS,
    .internal = nullptr,
};

}
