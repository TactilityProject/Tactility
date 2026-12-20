// SPDX-License-Identifier: Apache-2.0
#include "jpeg_private.h"
#include "tjpgd/tjpgd.h"

#include <tactility/memory.h>

// The work area that TJpgDec needs for most images is 3100 bytes, plus 320 bytes for JD_FASTDECODE 1
#define WORK_AREA_SIZE 4096

struct SwDecodeContext {
    const struct JpegReader* reader;
    enum DisplayColorFormat format;
    size_t bytes_per_pixel;
    JpegBlockCallback callback;
    void* callback_context;
    bool stopped;
};

static size_t input_function(JDEC* decoder, uint8_t* buffer, size_t length) {
    const struct SwDecodeContext* context = decoder->device;
    return context->reader->read(context->reader->source, buffer, length);
}

static int output_function(JDEC* decoder, void* bitmap, JRECT* rect) {
    struct SwDecodeContext* context = decoder->device;
    const int width = rect->right - rect->left + 1;
    const int height = rect->bottom - rect->top + 1;
    jpeg_convert_rgb888(bitmap, (size_t)width * (size_t)height, context->format);
    const struct JpegBlock block = {
        .x = rect->left,
        .y = rect->top,
        .width = width,
        .height = height,
        .stride_bytes = (size_t)width * context->bytes_per_pixel,
        .pixels = bitmap,
    };
    if (!context->callback(&block, context->callback_context)) {
        context->stopped = true;
        return 0;
    }
    return 1;
}

static error_t to_error(JRESULT result) {
    switch (result) {
        case JDR_OK:
            return ERROR_NONE;
        case JDR_MEM1:
            return ERROR_OUT_OF_MEMORY;
        case JDR_MEM2: // A header segment is larger than the input buffer
        case JDR_FMT2:
        case JDR_FMT3:
            return ERROR_NOT_SUPPORTED;
        case JDR_INTR:
            return ERROR_INVALID_STATE;
        case JDR_INP:
        case JDR_PAR:
        case JDR_FMT1:
        default:
            return ERROR_INVALID_ARGUMENT;
    }
}

error_t jpeg_sw_decode(const struct JpegReader* reader, const struct JpegDecodeConfig* config, JpegBlockCallback callback, void* context) {
    const struct MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    void* work_area = memory_alloc_with_policy(WORK_AREA_SIZE, &policy);
    JDEC* decoder = memory_alloc_with_policy(sizeof(JDEC), &policy);
    if (work_area == NULL || decoder == NULL) {
        memory_free(work_area);
        memory_free(decoder);
        return ERROR_OUT_OF_MEMORY;
    }

    struct SwDecodeContext decode_context = {
        .reader = reader,
        .format = config->format,
        .bytes_per_pixel = jpeg_bytes_per_pixel(config->format),
        .callback = callback,
        .callback_context = context,
        .stopped = false,
    };

    JRESULT result = jd_prepare(decoder, input_function, work_area, WORK_AREA_SIZE, &decode_context);
    if (result == JDR_OK) {
        result = jd_decomp(decoder, output_function, (uint8_t)config->scale);
    }

    memory_free(decoder);
    memory_free(work_area);
    return decode_context.stopped ? ERROR_INVALID_STATE : to_error(result);
}
