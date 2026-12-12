// SPDX-License-Identifier: Apache-2.0
#include "jpeg_private.h"

#if JPEG_HW_DECODER_SUPPORTED

#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>

#include <driver/jpeg_decode.h>

#define TAG "jpeg"

// The mutex is never destroyed, so a decode that runs while the module stops can still use it
static struct Mutex hw_mutex = { .handle = NULL };
static jpeg_decoder_handle_t hw_engine = NULL;

void jpeg_hw_init(void) {
    if (hw_mutex.handle == NULL) {
        mutex_construct(&hw_mutex);
    }
}

void jpeg_hw_deinit(void) {
    if (hw_mutex.handle == NULL) {
        return;
    }
    // Waits for a running decode
    mutex_lock(&hw_mutex);
    if (hw_engine != NULL) {
        jpeg_del_decoder_engine(hw_engine);
        hw_engine = NULL;
    }
    mutex_unlock(&hw_mutex);
}

static bool get_decode_config(enum DisplayColorFormat format, jpeg_decode_cfg_t* config) {
    config->conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
    switch (format) {
        case DISPLAY_COLOR_FORMAT_RGB565:
            // Element order BGR is little endian
            config->output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
            config->rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
            return true;
        case DISPLAY_COLOR_FORMAT_RGB565_SWAPPED:
            config->output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
            config->rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_RGB;
            return true;
        case DISPLAY_COLOR_FORMAT_RGB888:
            config->output_format = JPEG_DECODE_OUT_FORMAT_RGB888;
            config->rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_RGB;
            return true;
        default:
            // The hardware outputs grayscale only for grayscale images
            return false;
    }
}

bool jpeg_hw_supports_format(enum DisplayColorFormat format) {
    jpeg_decode_cfg_t decode_config;
    return get_decode_config(format, &decode_config);
}

error_t jpeg_hw_decode(const uint8_t* data, size_t size, const struct JpegHeader* header, enum DisplayColorFormat format, struct PixelBuffer** out_buffer) {
    jpeg_decode_cfg_t decode_config;
    if (hw_mutex.handle == NULL || !get_decode_config(format, &decode_config)) {
        return ERROR_NOT_SUPPORTED;
    }

    // The output is padded to whole MCUs
    const int width = header->info.width;
    const int height = header->info.height;
    const int padded_width = (width + header->mcu_width - 1) / header->mcu_width * header->mcu_width;
    const int padded_height = (height + header->mcu_height - 1) / header->mcu_height * header->mcu_height;
    const size_t stride = (size_t)padded_width * jpeg_bytes_per_pixel(format);
    const size_t image_size = jpeg_image_size(stride, padded_height);
    if (image_size == 0) {
        return ERROR_OUT_OF_MEMORY;
    }

    const jpeg_decode_memory_alloc_cfg_t memory_config = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    size_t allocated_size = 0;
    uint8_t* pixels = jpeg_alloc_decoder_mem(image_size, &memory_config, &allocated_size);
    if (pixels == NULL) {
        return ERROR_OUT_OF_MEMORY;
    }

    mutex_lock(&hw_mutex);
    esp_err_t result = ESP_OK;
    if (hw_engine == NULL) {
        const jpeg_decode_engine_cfg_t engine_config = { .intr_priority = 0, .timeout_ms = 1000 };
        result = jpeg_new_decoder_engine(&engine_config, &hw_engine);
    }
    uint32_t out_size = 0;
    if (result == ESP_OK) {
        result = jpeg_decoder_process(hw_engine, &decode_config, data, size, pixels, allocated_size, &out_size);
    }
    mutex_unlock(&hw_mutex);

    if (result != ESP_OK) {
        LOG_D(TAG, "Hardware decoding failed: %s", esp_err_to_name(result));
        memory_free(pixels);
        return ERROR_NOT_SUPPORTED;
    }

    // jpeg_alloc_decoder_mem() allocates with heap_caps, which memory_free() releases
    *out_buffer = pixel_buffer_adopt(pixels, format, width, height, stride);
    if (*out_buffer == NULL) {
        memory_free(pixels);
        return ERROR_OUT_OF_MEMORY;
    }
    return ERROR_NONE;
}

#endif
