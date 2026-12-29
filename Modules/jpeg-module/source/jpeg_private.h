// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <jpeg/jpeg.h>

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Reads `length` bytes into `buffer`, or skips them when `buffer` is NULL. Returns the number of bytes read or skipped. */
typedef size_t (*JpegReadFunction)(void* source, uint8_t* buffer, size_t length);

struct JpegReader {
    JpegReadFunction read;
    void* source;
};

struct JpegMemorySource {
    const uint8_t* data;
    size_t size;
    size_t position;
};

void jpeg_reader_init_memory(struct JpegReader* reader, struct JpegMemorySource* source, const void* data, size_t size);

void jpeg_reader_init_file(struct JpegReader* reader, FILE* file);

struct JpegHeader {
    struct JpegInfo info;
    /** True for SOF0 (baseline DCT) */
    bool baseline;
    /** MCU size in pixels */
    int mcu_width;
    int mcu_height;
};

error_t jpeg_read_header(const struct JpegReader* reader, struct JpegHeader* out_header);

/** Bytes per pixel of the formats that jpeg-module can output, 0 for unsupported formats */
size_t jpeg_bytes_per_pixel(enum DisplayColorFormat format);

/** Converts RGB888 pixels to `format`, in place */
void jpeg_convert_rgb888(uint8_t* pixels, size_t count, enum DisplayColorFormat format);

int jpeg_scaled_size(int size, enum JpegScale scale);

/** Size in bytes of an image of `width` by `height` pixels with rows of `stride` bytes, 0 when it doesn't fit in size_t */
size_t jpeg_image_size(size_t stride, int height);

error_t jpeg_sw_decode(const struct JpegReader* reader, const struct JpegDecodeConfig* config, JpegBlockCallback callback, void* context);

#ifdef ESP_PLATFORM
#include <soc/soc_caps.h>
#endif

#if SOC_JPEG_CODEC_SUPPORTED
#define JPEG_HW_DECODER_SUPPORTED 1

#include <enhanced/jpeg_decode_enhanced.h>

void jpeg_hw_init(void);

void jpeg_hw_deinit(void);

bool jpeg_hw_supports_format(enum DisplayColorFormat format);

/** Returns an error when the image or format isn't supported by the hardware decoder, so the caller can fall back to the software decoder */
error_t jpeg_hw_decode(const uint8_t* data, size_t size, const struct JpegHeader* header, enum DisplayColorFormat format, struct PixelBuffer** out_buffer);
#else
#define JPEG_HW_DECODER_SUPPORTED 0
#endif

#ifdef __cplusplus
}
#endif
