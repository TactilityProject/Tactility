// SPDX-License-Identifier: Apache-2.0
#include "jpeg_private.h"

size_t jpeg_bytes_per_pixel(enum DisplayColorFormat format) {
    switch (format) {
        case DISPLAY_COLOR_FORMAT_RGB565:
        case DISPLAY_COLOR_FORMAT_RGB565_SWAPPED:
        case DISPLAY_COLOR_FORMAT_BGR565:
        case DISPLAY_COLOR_FORMAT_BGR565_SWAPPED:
            return 2;
        case DISPLAY_COLOR_FORMAT_RGB888:
            return 3;
        case DISPLAY_COLOR_FORMAT_GRAYSCALE8:
            return 1;
        case DISPLAY_COLOR_FORMAT_MONOCHROME:
        default:
            return 0;
    }
}

int jpeg_scaled_size(int size, enum JpegScale scale) {
    return size >> (int)scale;
}

// Every target pixel is smaller than or equal to the source pixel, so converting from the start
// never overwrites source bytes that weren't read yet
void jpeg_convert_rgb888(uint8_t* pixels, size_t count, enum DisplayColorFormat format) {
    const uint8_t* source = pixels;
    switch (format) {
        case DISPLAY_COLOR_FORMAT_RGB888:
            break;
        case DISPLAY_COLOR_FORMAT_GRAYSCALE8:
            for (size_t i = 0; i < count; i++, source += 3) {
                const uint32_t luma = (uint32_t)source[0] * 299 + (uint32_t)source[1] * 587 + (uint32_t)source[2] * 114;
                pixels[i] = (uint8_t)(luma / 1000);
            }
            break;
        case DISPLAY_COLOR_FORMAT_RGB565:
        case DISPLAY_COLOR_FORMAT_RGB565_SWAPPED:
        case DISPLAY_COLOR_FORMAT_BGR565:
        case DISPLAY_COLOR_FORMAT_BGR565_SWAPPED: {
            const bool bgr = format == DISPLAY_COLOR_FORMAT_BGR565 || format == DISPLAY_COLOR_FORMAT_BGR565_SWAPPED;
            const bool swapped = format == DISPLAY_COLOR_FORMAT_RGB565_SWAPPED || format == DISPLAY_COLOR_FORMAT_BGR565_SWAPPED;
            for (size_t i = 0; i < count; i++, source += 3) {
                const uint16_t first = bgr ? source[2] : source[0];
                const uint16_t last = bgr ? source[0] : source[2];
                const uint16_t value = (uint16_t)(((first >> 3) << 11) | ((source[1] >> 2) << 5) | (last >> 3));
                // Native byte order is little endian, swapped is big endian
                pixels[i * 2] = swapped ? (uint8_t)(value >> 8) : (uint8_t)value;
                pixels[i * 2 + 1] = swapped ? (uint8_t)value : (uint8_t)(value >> 8);
            }
            break;
        }
        case DISPLAY_COLOR_FORMAT_MONOCHROME:
        default:
            break;
    }
}
