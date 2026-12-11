// SPDX-License-Identifier: MIT
// Based on LVGL's lv_lodepng.c (MIT license, Copyright (c) 2020 LVGL Kft), adapted to decode with jpeg-module.

#include <jpeg_decoder.h>

#include <jpeg/jpeg.h>
#include <tactility/memory.h>

#include <lvgl.h>
#include <src/core/lv_global.h>
#include <src/image/lv_image_decoder_private.h>

#define DECODER_NAME "JPEG"

#define image_cache_draw_buf_handlers &(LV_GLOBAL_DEFAULT()->image_cache_draw_buf_handlers)

static bool read_exact(lv_fs_file_t* file, uint8_t* buffer, uint32_t length) {
    uint32_t read_count = 0;
    return lv_fs_read(file, buffer, length, &read_count) == LV_FS_RES_OK && read_count == length;
}

/** Finds the frame header of the JPEG file that is opened at its start */
static lv_result_t read_file_info(lv_fs_file_t* file, struct JpegInfo* info) {
    uint8_t buffer[9];
    if (!read_exact(file, buffer, 2) || buffer[0] != 0xFF || buffer[1] != 0xD8) return LV_RESULT_INVALID;

    for (;;) {
        if (!read_exact(file, buffer, 1) || buffer[0] != 0xFF) return LV_RESULT_INVALID;
        uint8_t marker;
        do {
            if (!read_exact(file, &marker, 1)) return LV_RESULT_INVALID;
        } while (marker == 0xFF);

        // Markers without a length field
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        // EOI or SOS before the frame header
        if (marker == 0xD9 || marker == 0xDA) return LV_RESULT_INVALID;

        if (!read_exact(file, buffer, 2)) return LV_RESULT_INVALID;
        const uint32_t length = ((uint32_t)buffer[0] << 8) | buffer[1];
        if (length < 2) return LV_RESULT_INVALID;

        // SOF markers, except C4 (DHT), C8 (JPG extension) and CC (DAC)
        const bool is_sof = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (!is_sof) {
            if (lv_fs_seek(file, length - 2, LV_FS_SEEK_CUR) != LV_FS_RES_OK) return LV_RESULT_INVALID;
            continue;
        }

        // Precision (1), height (2), width (2)
        if (length < 7 || !read_exact(file, buffer, 5)) return LV_RESULT_INVALID;
        info->height = (buffer[1] << 8) | buffer[2];
        info->width = (buffer[3] << 8) | buffer[4];
        info->progressive = marker != 0xC0;
        return LV_RESULT_OK;
    }
}

static lv_result_t decoder_info(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* dsc, lv_image_header_t* header) {
    LV_UNUSED(decoder);

    struct JpegInfo info;
    if (dsc->src_type == LV_IMAGE_SRC_FILE) {
        if (read_file_info(&dsc->file, &info) != LV_RESULT_OK) return LV_RESULT_INVALID;
    } else if (dsc->src_type == LV_IMAGE_SRC_VARIABLE) {
        const lv_image_dsc_t* image_dsc = dsc->src;
        if (jpeg_get_info(image_dsc->data, image_dsc->data_size, &info) != ERROR_NONE) return LV_RESULT_INVALID;
    } else {
        return LV_RESULT_INVALID;
    }

    // Only baseline images can be decoded
    if (info.progressive || info.width == 0 || info.height == 0) return LV_RESULT_INVALID;

    header->cf = LV_COLOR_FORMAT_RGB565;
    header->w = info.width;
    header->h = info.height;
    return LV_RESULT_OK;
}

/** Reads a whole file through lv_fs, so LVGL drive letter paths ("A:...") work */
static uint8_t* load_file(const char* path, size_t* out_size) {
    lv_fs_file_t file;
    if (lv_fs_open(&file, path, LV_FS_MODE_RD) != LV_FS_RES_OK) return NULL;

    uint8_t* data = NULL;
    uint32_t size = 0;
    if (lv_fs_seek(&file, 0, LV_FS_SEEK_END) == LV_FS_RES_OK &&
        lv_fs_tell(&file, &size) == LV_FS_RES_OK &&
        size > 0 &&
        lv_fs_seek(&file, 0, LV_FS_SEEK_SET) == LV_FS_RES_OK) {
        const struct MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
        data = memory_alloc_with_policy(size, &policy);
        if (data != NULL && !read_exact(&file, data, size)) {
            memory_free(data);
            data = NULL;
        }
    }
    lv_fs_close(&file);
    *out_size = size;
    return data;
}

/** Decodes a JPEG into an RGB565 draw buffer */
static lv_draw_buf_t* decode_jpeg_data(const uint8_t* jpeg_data, size_t jpeg_data_size) {
    const struct JpegDecodeConfig config = { .format = DISPLAY_COLOR_FORMAT_RGB565, .scale = JPEG_SCALE_1_1 };
    struct PixelBuffer* pixels = NULL;
    const error_t error = jpeg_decode(jpeg_data, jpeg_data_size, &config, &pixels);
    if (error != ERROR_NONE) {
        LV_LOG_WARN("error %d", error);
        return NULL;
    }

    const int width = pixel_buffer_get_width(pixels);
    const int height = pixel_buffer_get_height(pixels);
    lv_draw_buf_t* decoded = lv_draw_buf_create_ex(image_cache_draw_buf_handlers, width, height, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
    if (decoded != NULL) {
        const size_t row_bytes = (size_t)width * 2;
        for (int y = 0; y < height; y++) {
            lv_memcpy(decoded->data + (size_t)y * decoded->header.stride, pixel_buffer_get_row(pixels, y), row_bytes);
        }
    }

    pixel_buffer_free(pixels);
    return decoded;
}

static lv_result_t decoder_open(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* dsc) {
    LV_PROFILER_DECODER_BEGIN_TAG("jpeg_decoder_open");

    lv_draw_buf_t* decoded = NULL;
    if (dsc->src_type == LV_IMAGE_SRC_FILE) {
        size_t size = 0;
        uint8_t* data = load_file(dsc->src, &size);
        if (data == NULL) {
            LV_LOG_WARN("Failed to load %s", (const char*)dsc->src);
            LV_PROFILER_DECODER_END_TAG("jpeg_decoder_open");
            return LV_RESULT_INVALID;
        }
        decoded = decode_jpeg_data(data, size);
        memory_free(data);
    } else if (dsc->src_type == LV_IMAGE_SRC_VARIABLE) {
        const lv_image_dsc_t* image_dsc = dsc->src;
        decoded = decode_jpeg_data(image_dsc->data, image_dsc->data_size);
    }

    if (decoded == NULL) {
        LV_LOG_WARN("Error decoding JPEG");
        LV_PROFILER_DECODER_END_TAG("jpeg_decoder_open");
        return LV_RESULT_INVALID;
    }

    lv_draw_buf_t* adjusted = lv_image_decoder_post_process(dsc, decoded);
    if (adjusted == NULL) {
        lv_draw_buf_destroy(decoded);
        LV_PROFILER_DECODER_END_TAG("jpeg_decoder_open");
        return LV_RESULT_INVALID;
    }

    // The adjusted draw buffer is newly allocated
    if (adjusted != decoded) {
        lv_draw_buf_destroy(decoded);
        decoded = adjusted;
    }

    dsc->decoded = decoded;

    if (dsc->args.no_cache || !lv_image_cache_is_enabled()) {
        LV_PROFILER_DECODER_END_TAG("jpeg_decoder_open");
        return LV_RESULT_OK;
    }

    lv_image_cache_data_t search_key;
    search_key.src_type = dsc->src_type;
    search_key.src = dsc->src;
    search_key.slot.size = decoded->data_size;

    lv_cache_entry_t* entry = lv_image_decoder_add_to_cache(decoder, &search_key, decoded, NULL);
    if (entry == NULL) {
        LV_PROFILER_DECODER_END_TAG("jpeg_decoder_open");
        return LV_RESULT_INVALID;
    }
    dsc->cache_entry = entry;

    LV_PROFILER_DECODER_END_TAG("jpeg_decoder_open");
    return LV_RESULT_OK;
}

static void decoder_close(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* dsc) {
    LV_UNUSED(decoder);
    if (dsc->args.no_cache || !lv_image_cache_is_enabled()) {
        lv_draw_buf_destroy((lv_draw_buf_t*)dsc->decoded);
    }
}

void lvgl_jpeg_decoder_init(void) {
    lv_image_decoder_t* decoder = lv_image_decoder_create();
    lv_image_decoder_set_info_cb(decoder, decoder_info);
    lv_image_decoder_set_open_cb(decoder, decoder_open);
    lv_image_decoder_set_close_cb(decoder, decoder_close);
    decoder->name = DECODER_NAME;
}
