#include "save_png.h"

#include <lodepng/lodepng.h>
#include <stdio.h>

bool lv_screenshot_save_png_file(const uint8_t* image, uint32_t w, uint32_t h, uint32_t bpp, const char* filename) {
    unsigned char* png = NULL;
    size_t png_size = 0;
    unsigned error;
    if (bpp == 32) {
        error = lodepng_encode32(&png, &png_size, image, w, h);
    } else if (bpp == 24) {
        error = lodepng_encode24(&png, &png_size, image, w, h);
    } else {
        return false;
    }
    if (error) {
        lodepng_free(png);
        return false;
    }

    bool success = false;
    FILE* file = fopen(filename, "wb");
    if (file != NULL) {
        success = fwrite(png, 1, png_size, file) == png_size;
        success = fclose(file) == 0 && success;
    }
    lodepng_free(png);
    return success;
}
