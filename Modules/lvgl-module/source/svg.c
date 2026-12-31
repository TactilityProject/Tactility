// SPDX-License-Identifier: Apache-2.0
#include <lvgl/svg.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include <nanosvg.h>
#include <nanosvgrast.h>

#define SVG_DPI 96.0f
// (size_t)size * size * 4 must fit in size_t on 32-bit targets.
#define SVG_MAX_SIZE 32767u
// The stride of an LVGL image header has 16 bits, so an aligned ARGB8888 row must not be longer
#define SVG_MAX_WIDTH ((UINT16_MAX - 64u) / 4u)
// The rows that lvgl_svg_rasterize_cover_rgb565() draws at a time
#define SVG_STRIP_HEIGHT 128u

/** Parses the text and frees it. @return NULL when there is no memory. The image has no size when the text is invalid. */
static NSVGimage* parse(char* text) {
    NSVGimage* image = nsvgParse(text, "px", SVG_DPI);
    free(text);
    if (image != NULL && image->failed) {
        nsvgDelete(image);
        return NULL;
    }
    return image;
}

lv_draw_buf_t* lvgl_svg_rasterize_data(const char* data, size_t length, uint32_t size) {
    if (size == 0 || size > SVG_MAX_WIDTH) return NULL;

    // nanosvg modifies the text it parses
    char* text = malloc(length + 1);
    if (text == NULL) return NULL;
    memcpy(text, data, length);
    text[length] = '\0';
    NSVGimage* image = parse(text);
    if (image == NULL) return NULL;

    const float longest_side = image->width > image->height ? image->width : image->height;
    if (longest_side <= 0.0f) {
        nsvgDelete(image);
        return NULL;
    }

    NSVGrasterizer* rasterizer = nsvgCreateRasterizer();
    unsigned char* rgba = malloc((size_t)size * size * 4);
    lv_draw_buf_t* draw_buf = lv_draw_buf_create(size, size, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (rasterizer == NULL || rgba == NULL || draw_buf == NULL) {
        if (draw_buf != NULL) lv_draw_buf_destroy(draw_buf);
        free(rgba);
        if (rasterizer != NULL) nsvgDeleteRasterizer(rasterizer);
        nsvgDelete(image);
        return NULL;
    }

    const float scale = (float)size / longest_side;
    const float offset_x = ((float)size - image->width * scale) / 2.0f;
    const float offset_y = ((float)size - image->height * scale) / 2.0f;
    for (size_t i = 0; i < (size_t)size * size * 4; i++) {
        rgba[i] = 0;
    }
    nsvgRasterize(rasterizer, image, offset_x, offset_y, scale, rgba, (int)size, (int)size, (int)size * 4);
    // The drawing isn't complete when nanosvg runs out of memory
    if (rasterizer->failed) {
        lv_draw_buf_destroy(draw_buf);
        free(rgba);
        nsvgDeleteRasterizer(rasterizer);
        nsvgDelete(image);
        return NULL;
    }

    // nanosvg outputs RGBA bytes, LVGL's ARGB8888 is BGRA in memory
    for (uint32_t y = 0; y < size; y++) {
        const unsigned char* source = rgba + (size_t)y * size * 4;
        lv_color32_t* target = (lv_color32_t*)(draw_buf->data + (size_t)y * draw_buf->header.stride);
        for (uint32_t x = 0; x < size; x++) {
            target[x].red = source[x * 4];
            target[x].green = source[x * 4 + 1];
            target[x].blue = source[x * 4 + 2];
            target[x].alpha = source[x * 4 + 3];
        }
    }

    free(rgba);
    nsvgDeleteRasterizer(rasterizer);
    nsvgDelete(image);
    return draw_buf;
}

uint8_t* lvgl_svg_rasterize_rgba(const char* data, size_t length, LvglSvgSizeFn choose_size, void* context, uint32_t* out_width, uint32_t* out_height) {
    // nanosvg modifies the text it parses
    char* text = malloc(length + 1);
    if (text == NULL) return NULL;
    memcpy(text, data, length);
    text[length] = '\0';
    NSVGimage* image = parse(text);
    if (image == NULL) return NULL;
    if (image->width <= 0.0f || image->height <= 0.0f) {
        nsvgDelete(image);
        return NULL;
    }

    uint32_t width = 0;
    uint32_t height = 0;
    choose_size(image->width, image->height, context, &width, &height);
    if (width == 0 || height == 0 || width > SVG_MAX_WIDTH || height > SVG_MAX_WIDTH) {
        nsvgDelete(image);
        return NULL;
    }

    NSVGrasterizer* rasterizer = nsvgCreateRasterizer();
    uint8_t* rgba = calloc((size_t)width * height, 4);
    if (rasterizer == NULL || rgba == NULL) {
        free(rgba);
        if (rasterizer != NULL) nsvgDeleteRasterizer(rasterizer);
        nsvgDelete(image);
        return NULL;
    }

    const float scale_x = (float)width / image->width;
    const float scale_y = (float)height / image->height;
    const float scale = scale_x < scale_y ? scale_x : scale_y;
    const float offset_x = ((float)width - image->width * scale) / 2.0f;
    const float offset_y = ((float)height - image->height * scale) / 2.0f;
    nsvgRasterize(rasterizer, image, offset_x, offset_y, scale, rgba, (int)width, (int)height, (int)width * 4);
    // The drawing isn't complete when nanosvg runs out of memory
    if (rasterizer->failed) {
        free(rgba);
        nsvgDeleteRasterizer(rasterizer);
        nsvgDelete(image);
        return NULL;
    }

    nsvgDeleteRasterizer(rasterizer);
    nsvgDelete(image);
    *out_width = width;
    *out_height = height;
    return rgba;
}

/** Replaces a grey, in the RGBA byte order of nanosvg, by the mix of two colours at its lightness. Keeps the alpha. */
static unsigned int mix_grey(unsigned int color, lv_color_t black, lv_color_t white) {
    const lv_color_t mixed = lv_color_mix(white, black, (uint8_t)(color & 0xFF));
    return (color & 0xFF000000u) | ((unsigned int)mixed.blue << 16) | ((unsigned int)mixed.green << 8) | mixed.red;
}

static void mix_paint(NSVGpaint* paint, lv_color_t black, lv_color_t white) {
    if (paint->type == NSVG_PAINT_COLOR) {
        paint->color = mix_grey(paint->color, black, white);
    } else if (paint->type == NSVG_PAINT_LINEAR_GRADIENT || paint->type == NSVG_PAINT_RADIAL_GRADIENT) {
        for (int i = 0; i < paint->gradient->nstops; i++) {
            paint->gradient->stops[i].color = mix_grey(paint->gradient->stops[i].color, black, white);
        }
    }
}

error_t lvgl_svg_rasterize_cover_rgb565(const char* data, size_t length, lv_color_t black, lv_color_t white, uint32_t width, uint32_t height, uint16_t* pixels) {
    if (width == 0 || height == 0 || width > SVG_MAX_WIDTH || height > SVG_MAX_WIDTH) return ERROR_INVALID_ARGUMENT;

    // nanosvg modifies the text it parses
    char* text = malloc(length + 1);
    if (text == NULL) return ERROR_OUT_OF_MEMORY;
    memcpy(text, data, length);
    text[length] = '\0';
    NSVGimage* image = parse(text);
    if (image == NULL) return ERROR_OUT_OF_MEMORY;
    if (image->width <= 0.0f || image->height <= 0.0f) {
        nsvgDelete(image);
        return ERROR_INVALID_ARGUMENT;
    }
    for (NSVGshape* shape = image->shapes; shape != NULL; shape = shape->next) {
        mix_paint(&shape->fill, black, white);
        mix_paint(&shape->stroke, black, white);
    }

    // Drawn in strips, as RGBA pixels need twice the memory of the image
    const uint32_t strip_height = height < SVG_STRIP_HEIGHT ? height : SVG_STRIP_HEIGHT;
    NSVGrasterizer* rasterizer = nsvgCreateRasterizer();
    uint8_t* rgba = malloc((size_t)width * strip_height * 4);
    error_t error = rasterizer != NULL && rgba != NULL ? ERROR_NONE : ERROR_OUT_OF_MEMORY;

    const float scale_x = (float)width / image->width;
    const float scale_y = (float)height / image->height;
    const float scale = scale_x > scale_y ? scale_x : scale_y;
    const float offset_x = ((float)width - image->width * scale) / 2.0f;
    const float offset_y = ((float)height - image->height * scale) / 2.0f;
    for (uint32_t top = 0; top < height && error == ERROR_NONE; top += strip_height) {
        const uint32_t rows = height - top < strip_height ? height - top : strip_height;
        nsvgRasterize(rasterizer, image, offset_x, offset_y - (float)top, scale, rgba, (int)width, (int)rows, (int)width * 4);
        // The drawing isn't complete when nanosvg runs out of memory
        if (rasterizer->failed) {
            error = ERROR_OUT_OF_MEMORY;
            break;
        }
        const uint8_t* source = rgba;
        uint16_t* target = pixels + (size_t)top * width;
        for (size_t i = 0; i < (size_t)width * rows; i++, source += 4) {
            const lv_color_t color = lv_color_make(source[0], source[1], source[2]);
            target[i] = lv_color_to_u16(lv_color_mix(color, black, source[3]));
        }
    }

    free(rgba);
    if (rasterizer != NULL) nsvgDeleteRasterizer(rasterizer);
    nsvgDelete(image);
    return error;
}

/** Reads a whole file, terminated with a zero byte. Free the result with free(). */
static char* read_file(const char* path, size_t* out_length, error_t* out_error) {
    *out_error = ERROR_NOT_FOUND;
    FILE* file = fopen(path, "rb");
    if (file == NULL) return NULL;

    char* data = NULL;
    if (fseek(file, 0, SEEK_END) == 0) {
        const long length = ftell(file);
        if (length > 0 && fseek(file, 0, SEEK_SET) == 0) {
            data = malloc((size_t)length + 1);
            if (data == NULL) {
                *out_error = ERROR_OUT_OF_MEMORY;
            } else if (fread(data, 1, (size_t)length, file) == (size_t)length) {
                data[length] = '\0';
                *out_length = (size_t)length;
            } else {
                free(data);
                data = NULL;
            }
        }
    }
    fclose(file);
    return data;
}

lv_draw_buf_t* lvgl_svg_rasterize_file(const char* path, uint32_t size) {
    size_t length = 0;
    error_t error;
    char* data = read_file(path, &length, &error);
    if (data == NULL) return NULL;
    lv_draw_buf_t* draw_buf = lvgl_svg_rasterize_data(data, length, size);
    free(data);
    return draw_buf;
}

error_t lvgl_svg_rasterize_file_fit(const char* path, uint32_t max_width, uint32_t max_height, struct LvglSvgFitResult* out_result) {
    if (max_width == 0 || max_height == 0 || max_width > SVG_MAX_SIZE || max_height > SVG_MAX_SIZE) return ERROR_INVALID_ARGUMENT;
    if (max_width > SVG_MAX_WIDTH) max_width = SVG_MAX_WIDTH;

    size_t length = 0;
    error_t error;
    char* text = read_file(path, &length, &error);
    if (text == NULL) return error;
    // nanosvg modifies the text it parses
    NSVGimage* image = parse(text);
    if (image == NULL) return ERROR_OUT_OF_MEMORY;
    if (image->width <= 0.0f || image->height <= 0.0f) {
        nsvgDelete(image);
        return ERROR_INVALID_ARGUMENT;
    }

    const float scale_x = (float)max_width / image->width;
    const float scale_y = (float)max_height / image->height;
    const float scale = scale_x < scale_y ? scale_x : scale_y;
    uint32_t width = (uint32_t)lroundf(image->width * scale);
    uint32_t height = (uint32_t)lroundf(image->height * scale);
    if (width == 0) width = 1;
    if (height == 0) height = 1;
    if (width > max_width) width = max_width;
    if (height > max_height) height = max_height;

    NSVGrasterizer* rasterizer = nsvgCreateRasterizer();
    lv_draw_buf_t* draw_buf = lv_draw_buf_create(width, height, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (rasterizer == NULL || draw_buf == NULL) {
        if (draw_buf != NULL) lv_draw_buf_destroy(draw_buf);
        if (rasterizer != NULL) nsvgDeleteRasterizer(rasterizer);
        nsvgDelete(image);
        return ERROR_OUT_OF_MEMORY;
    }

    // Rasterized straight into the draw buffer, which saves a second buffer of the same size
    const uint32_t stride = draw_buf->header.stride;
    memset(draw_buf->data, 0, (size_t)stride * height);
    nsvgRasterize(rasterizer, image, 0.0f, 0.0f, scale, draw_buf->data, (int)width, (int)height, (int)stride);
    // The drawing isn't complete when nanosvg runs out of memory
    if (rasterizer->failed) {
        lv_draw_buf_destroy(draw_buf);
        nsvgDeleteRasterizer(rasterizer);
        nsvgDelete(image);
        return ERROR_OUT_OF_MEMORY;
    }

    // nanosvg outputs RGBA bytes, LVGL's ARGB8888 is BGRA in memory
    for (uint32_t y = 0; y < height; y++) {
        uint8_t* pixel = draw_buf->data + (size_t)y * stride;
        for (uint32_t x = 0; x < width; x++, pixel += 4) {
            const uint8_t red = pixel[0];
            pixel[0] = pixel[2];
            pixel[2] = red;
        }
    }

    out_result->buffer = draw_buf;
    out_result->document_width = image->width;
    out_result->document_height = image->height;
    out_result->scale = scale;
    nsvgDeleteRasterizer(rasterizer);
    nsvgDelete(image);
    return ERROR_NONE;
}

lv_draw_buf_t* lvgl_svg_rasterize_variants(
    const char* colour_data, size_t colour_length,
    const char* mono_data, size_t mono_length,
    bool prefer_mono, uint32_t size, bool* out_is_mono
) {
    for (int attempt = 0; attempt < 2; attempt++) {
        const bool mono = prefer_mono == (attempt == 0);
        const char* data = mono ? mono_data : colour_data;
        const size_t length = mono ? mono_length : colour_length;
        if (data == NULL) continue;
        lv_draw_buf_t* draw_buf = lvgl_svg_rasterize_data(data, length, size);
        if (draw_buf != NULL) {
            if (out_is_mono != NULL) *out_is_mono = mono;
            return draw_buf;
        }
    }
    return NULL;
}

lv_draw_buf_t* lvgl_svg_rasterize_file_variants(
    const char* colour_path, const char* mono_path,
    bool prefer_mono, uint32_t size, bool* out_is_mono
) {
    for (int attempt = 0; attempt < 2; attempt++) {
        const bool mono = prefer_mono == (attempt == 0);
        const char* path = mono ? mono_path : colour_path;
        if (path == NULL) continue;
        lv_draw_buf_t* draw_buf = lvgl_svg_rasterize_file(path, size);
        if (draw_buf != NULL) {
            if (out_is_mono != NULL) *out_is_mono = mono;
            return draw_buf;
        }
    }
    return NULL;
}

void lvgl_svg_round_corners(lv_draw_buf_t* draw_buf, uint32_t radius) {
    const uint32_t width = draw_buf->header.w;
    const uint32_t height = draw_buf->header.h;
    if (radius == 0) return;
    if (radius > width / 2) radius = width / 2;
    if (radius > height / 2) radius = height / 2;

    const float r = (float)radius;
    for (uint32_t dy = 0; dy < radius; dy++) {
        for (uint32_t dx = 0; dx < radius; dx++) {
            // Pixel centre relative to the centre of the corner circle
            const float px = r - (float)dx - 0.5f;
            const float py = r - (float)dy - 0.5f;
            const float distance = sqrtf(px * px + py * py);
            // One pixel wide linear edge
            float coverage = r - distance + 0.5f;
            if (coverage >= 1.0f) continue;
            if (coverage < 0.0f) coverage = 0.0f;

            const uint32_t xs[2] = { dx, width - 1 - dx };
            const uint32_t ys[2] = { dy, height - 1 - dy };
            for (int i = 0; i < 2; i++) {
                for (int j = 0; j < 2; j++) {
                    lv_color32_t* row = (lv_color32_t*)(draw_buf->data + (size_t)ys[j] * draw_buf->header.stride);
                    row[xs[i]].alpha = (uint8_t)((float)row[xs[i]].alpha * coverage + 0.5f);
                }
            }
        }
    }
}

void lvgl_svg_desaturate(lv_draw_buf_t* draw_buf) {
    for (uint32_t y = 0; y < draw_buf->header.h; y++) {
        lv_color32_t* row = (lv_color32_t*)(draw_buf->data + (size_t)y * draw_buf->header.stride);
        for (uint32_t x = 0; x < draw_buf->header.w; x++) {
            // Rec. 601 luma weights in 1/256
            const uint8_t luma = (uint8_t)((row[x].red * 77 + row[x].green * 150 + row[x].blue * 29) >> 8);
            row[x].red = luma;
            row[x].green = luma;
            row[x].blue = luma;
        }
    }
}
