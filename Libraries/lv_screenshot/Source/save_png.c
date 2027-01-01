#include "save_png.h"

#include <lodepng/lodepng.h>
#include <stdio.h>
#include <tactility/file_ops.h>

struct WriteJob {
    const char* filename;
    const unsigned char* data;
    size_t size;
    bool success;
};

static void write_file(void* context) {
    struct WriteJob* job = context;
    FILE* file = fopen(job->filename, "wb");
    if (file != NULL) {
        job->success = fwrite(job->data, 1, job->size, file) == job->size;
        job->success = fclose(file) == 0 && job->success;
    }
}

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

    // The stack of the caller can be in external RAM
    struct WriteJob job = { .filename = filename, .data = png, .size = png_size, .success = false };
    const error_t run_error = file_ops_run(write_file, &job);
    lodepng_free(png);
    return run_error == ERROR_NONE && job.success;
}
