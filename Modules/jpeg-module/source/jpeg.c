// SPDX-License-Identifier: Apache-2.0
#include "jpeg_private.h"

#include <tactility/memory.h>

#include <string.h>

error_t jpeg_get_info(const void* data, size_t size, struct JpegInfo* out_info) {
    struct JpegMemorySource source;
    struct JpegReader reader;
    jpeg_reader_init_memory(&reader, &source, data, size);
    struct JpegHeader header;
    const error_t error = jpeg_read_header(&reader, &header);
    if (error == ERROR_NONE) {
        *out_info = header.info;
    }
    return error;
}

error_t jpeg_get_file_info(const char* path, struct JpegInfo* out_info) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return ERROR_NOT_FOUND;
    }
    struct JpegReader reader;
    jpeg_reader_init_file(&reader, file);
    struct JpegHeader header;
    const error_t error = jpeg_read_header(&reader, &header);
    fclose(file);
    if (error == ERROR_NONE) {
        *out_info = header.info;
    }
    return error;
}

/** Checks the configuration and the header, and calculates the output size */
static error_t prepare(const struct JpegReader* reader, const struct JpegDecodeConfig* config, struct JpegHeader* out_header, int* out_width, int* out_height) {
    if (jpeg_bytes_per_pixel(config->format) == 0 || config->scale < JPEG_SCALE_1_1 || config->scale > JPEG_SCALE_1_8) {
        return ERROR_NOT_SUPPORTED;
    }
    const error_t error = jpeg_read_header(reader, out_header);
    if (error != ERROR_NONE) {
        return error;
    }
    if (!out_header->baseline) {
        return ERROR_NOT_SUPPORTED;
    }
    *out_width = jpeg_scaled_size(out_header->info.width, config->scale);
    *out_height = jpeg_scaled_size(out_header->info.height, config->scale);
    // The image is smaller than the scale factor
    return (*out_width == 0 || *out_height == 0) ? ERROR_INVALID_ARGUMENT : ERROR_NONE;
}

static bool copy_block(const struct JpegBlock* block, void* context) {
    struct PixelBuffer* buffer = context;
    const size_t x_offset = (size_t)block->x * (block->stride_bytes / (size_t)block->width);
    for (int row = 0; row < block->height; row++) {
        uint8_t* target = (uint8_t*)pixel_buffer_get_row(buffer, block->y + row) + x_offset;
        memcpy(target, (const uint8_t*)block->pixels + (size_t)row * block->stride_bytes, block->stride_bytes);
    }
    return true;
}

/** Decodes into a new buffer with the software decoder. `reader` is positioned at the start of the image. */
static error_t sw_decode_to_buffer(const struct JpegReader* reader, const struct JpegDecodeConfig* config, int width, int height, struct PixelBuffer** out_buffer) {
    struct PixelBuffer* buffer = pixel_buffer_create(config->format, width, height);
    if (buffer == NULL) {
        return ERROR_OUT_OF_MEMORY;
    }
    const error_t error = jpeg_sw_decode(reader, config, copy_block, buffer);
    if (error != ERROR_NONE) {
        pixel_buffer_free(buffer);
        return error;
    }
    *out_buffer = buffer;
    return ERROR_NONE;
}

error_t jpeg_decode(const void* data, size_t size, const struct JpegDecodeConfig* config, struct PixelBuffer** out_buffer) {
    struct JpegMemorySource source;
    struct JpegReader reader;
    jpeg_reader_init_memory(&reader, &source, data, size);
    struct JpegHeader header;
    int width;
    int height;
    const error_t error = prepare(&reader, config, &header, &width, &height);
    if (error != ERROR_NONE) {
        return error;
    }

#if JPEG_HW_DECODER_SUPPORTED
    if (config->scale == JPEG_SCALE_1_1 && jpeg_hw_decode(data, size, &header, config->format, out_buffer) == ERROR_NONE) {
        return ERROR_NONE;
    }
#endif

    jpeg_reader_init_memory(&reader, &source, data, size);
    return sw_decode_to_buffer(&reader, config, width, height, out_buffer);
}

#if JPEG_HW_DECODER_SUPPORTED
/** Reads a whole file into external memory, for the hardware decoder */
static uint8_t* read_file(FILE* file, size_t* out_size) {
    if (fseek(file, 0, SEEK_END) != 0) {
        return NULL;
    }
    const long size = ftell(file);
    if (size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        return NULL;
    }
    const struct MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    uint8_t* data = memory_alloc_with_policy((size_t)size, &policy);
    if (data != NULL && fread(data, 1, (size_t)size, file) != (size_t)size) {
        memory_free(data);
        data = NULL;
    }
    *out_size = (size_t)size;
    return data;
}
#endif

error_t jpeg_decode_file(const char* path, const struct JpegDecodeConfig* config, struct PixelBuffer** out_buffer) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return ERROR_NOT_FOUND;
    }
    struct JpegReader reader;
    jpeg_reader_init_file(&reader, file);
    struct JpegHeader header;
    int width;
    int height;
    error_t error = prepare(&reader, config, &header, &width, &height);

#if JPEG_HW_DECODER_SUPPORTED
    if (error == ERROR_NONE && config->scale == JPEG_SCALE_1_1) {
        size_t size = 0;
        uint8_t* data = read_file(file, &size);
        if (data != NULL) {
            const error_t hw_error = jpeg_hw_decode(data, size, &header, config->format, out_buffer);
            memory_free(data);
            if (hw_error == ERROR_NONE) {
                fclose(file);
                return ERROR_NONE;
            }
        }
    }
#endif

    if (error == ERROR_NONE) {
        error = fseek(file, 0, SEEK_SET) == 0 ? sw_decode_to_buffer(&reader, config, width, height, out_buffer) : ERROR_INVALID_ARGUMENT;
    }
    fclose(file);
    return error;
}

error_t jpeg_decode_blocks(const void* data, size_t size, const struct JpegDecodeConfig* config, JpegBlockCallback callback, void* context) {
    struct JpegMemorySource source;
    struct JpegReader reader;
    jpeg_reader_init_memory(&reader, &source, data, size);
    struct JpegHeader header;
    int width;
    int height;
    const error_t error = prepare(&reader, config, &header, &width, &height);
    if (error != ERROR_NONE) {
        return error;
    }
    jpeg_reader_init_memory(&reader, &source, data, size);
    return jpeg_sw_decode(&reader, config, callback, context);
}

error_t jpeg_decode_file_blocks(const char* path, const struct JpegDecodeConfig* config, JpegBlockCallback callback, void* context) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return ERROR_NOT_FOUND;
    }
    struct JpegReader reader;
    jpeg_reader_init_file(&reader, file);
    struct JpegHeader header;
    int width;
    int height;
    error_t error = prepare(&reader, config, &header, &width, &height);
    if (error == ERROR_NONE) {
        error = fseek(file, 0, SEEK_SET) == 0 ? jpeg_sw_decode(&reader, config, callback, context) : ERROR_INVALID_ARGUMENT;
    }
    fclose(file);
    return error;
}
