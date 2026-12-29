// SPDX-License-Identifier: Apache-2.0
#include "jpeg_private.h"

#include <jpeg/module.h>

static error_t start(void) {
#if JPEG_HW_DECODER_SUPPORTED
    jpeg_hw_init();
#endif
    return ERROR_NONE;
}

static error_t stop(void) {
#if JPEG_HW_DECODER_SUPPORTED
    jpeg_hw_deinit();
#endif
    return ERROR_NONE;
}

#if JPEG_HW_DECODER_SUPPORTED
#include <enhanced/jpeg_decode_enhanced.h>
#include <enhanced/jpeg_ppa_pipeline.h>
#endif

static const struct ModuleSymbol SYMBOLS[] = {
    DEFINE_MODULE_SYMBOL(jpeg_get_info),
    DEFINE_MODULE_SYMBOL(jpeg_get_file_info),
    DEFINE_MODULE_SYMBOL(jpeg_decode),
    DEFINE_MODULE_SYMBOL(jpeg_decode_file),
    DEFINE_MODULE_SYMBOL(jpeg_decode_blocks),
    DEFINE_MODULE_SYMBOL(jpeg_decode_file_blocks),
#if JPEG_HW_DECODER_SUPPORTED
    DEFINE_MODULE_SYMBOL(jpeg_enh_strip_decoder_new),
    DEFINE_MODULE_SYMBOL(jpeg_enh_strip_decoder_del),
    DEFINE_MODULE_SYMBOL(jpeg_enh_decoder_process),
    DEFINE_MODULE_SYMBOL(jpeg_ppa_pipeline_new),
    DEFINE_MODULE_SYMBOL(jpeg_ppa_pipeline_del),
    DEFINE_MODULE_SYMBOL(jpeg_ppa_pipeline_get_decoder),
    DEFINE_MODULE_SYMBOL(jpeg_ppa_pipeline_process),
#endif
    MODULE_SYMBOL_TERMINATOR,
};

struct Module jpeg_module = {
    .name = "jpeg",
    .start = start,
    .stop = stop,
    .drivers = NULL,
    .symbols = SYMBOLS,
    .internal = NULL,
};
