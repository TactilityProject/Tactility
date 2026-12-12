// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/pixel_buffer.h>
#include <tactility/drivers/display.h>
#include <tactility/error.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Output size relative to the image. A scaled size is rounded down. */
enum JpegScale {
    JPEG_SCALE_1_1 = 0,
    JPEG_SCALE_1_2 = 1,
    JPEG_SCALE_1_4 = 2,
    JPEG_SCALE_1_8 = 3,
};

struct JpegInfo {
    /** Width of the image in pixels, before scaling */
    int width;
    /** Height of the image in pixels, before scaling */
    int height;
    /** True for progressive images. Only baseline images can be decoded. */
    bool progressive;
};

struct JpegDecodeConfig {
    /** Any format except DISPLAY_COLOR_FORMAT_MONOCHROME */
    enum DisplayColorFormat format;
    enum JpegScale scale;
};

/** A decoded part of the image, in output (scaled) coordinates */
struct JpegBlock {
    int x;
    int y;
    int width;
    int height;
    size_t stride_bytes;
    /** Pixels in the configured format. Only valid during the callback. */
    const void* pixels;
};

/**
 * Receives the decoded blocks of jpeg_decode_blocks(), from left to right and top to bottom.
 * @return true to continue, false to stop decoding
 */
typedef bool (*JpegBlockCallback)(const struct JpegBlock* block, void* context);

/**
 * Reads the size and type of a JPEG image from its headers.
 * @return ERROR_NONE on success, ERROR_INVALID_ARGUMENT when the data is not a valid JPEG image
 */
error_t jpeg_get_info(const void* data, size_t size, struct JpegInfo* out_info);

/** Like jpeg_get_info(), but reads the headers from a file. ERROR_NOT_FOUND when it can't be opened. */
error_t jpeg_get_file_info(const char* path, struct JpegInfo* out_info);

/**
 * Decodes a whole image. Uses the hardware JPEG decoder when the chip has one.
 * @param[out] out_buffer the decoded image. Release it with pixel_buffer_free().
 * @return ERROR_NONE on success, ERROR_NOT_SUPPORTED for progressive images or an unsupported format,
 * ERROR_INVALID_ARGUMENT for invalid data, ERROR_OUT_OF_MEMORY when allocating failed
 */
error_t jpeg_decode(const void* data, size_t size, const struct JpegDecodeConfig* config, struct PixelBuffer** out_buffer);

/** Like jpeg_decode(), but reads the image from a file. ERROR_NOT_FOUND when it can't be opened. */
error_t jpeg_decode_file(const char* path, const struct JpegDecodeConfig* config, struct PixelBuffer** out_buffer);

/**
 * Decodes an image in blocks of at most 16x16 pixels, using a few KB of memory.
 * This uses the software decoder, also on chips with a hardware JPEG decoder.
 * @return the errors of jpeg_decode(), or ERROR_INVALID_STATE when the callback stopped decoding
 */
error_t jpeg_decode_blocks(const void* data, size_t size, const struct JpegDecodeConfig* config, JpegBlockCallback callback, void* context);

/** Like jpeg_decode_blocks(), but streams the image from a file. ERROR_NOT_FOUND when it can't be opened. */
error_t jpeg_decode_file_blocks(const char* path, const struct JpegDecodeConfig* config, JpegBlockCallback callback, void* context);

#ifdef __cplusplus
}
#endif
