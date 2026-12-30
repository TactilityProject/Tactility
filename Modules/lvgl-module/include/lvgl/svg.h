// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>
#include <tactility/error.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Rasterizes SVG text into a square ARGB8888 draw buffer, scaled to fit and centered.
 * @param[in] data the SVG document
 * @param[in] length the number of bytes in @a data
 * @param[in] size width and height in pixels, from 1 to 16367
 * @return the draw buffer, to be freed with lv_draw_buf_destroy(), or NULL when the document can't be parsed or the size is out of range
 */
lv_draw_buf_t* lvgl_svg_rasterize_data(const char* data, size_t length, uint32_t size);

/**
 * Chooses the size of the image for the size of the document.
 * @param[in] document_width the width of the document in pixels
 * @param[in] document_height the height of the document in pixels
 * @param[in] context the context that was passed to lvgl_svg_rasterize_rgba()
 * @param[out] out_width the width of the image in pixels
 * @param[out] out_height the height of the image in pixels
 */
typedef void (*LvglSvgSizeFn)(float document_width, float document_height, void* context, uint32_t* out_width, uint32_t* out_height);

/**
 * Rasterizes SVG text into RGBA pixels, scaled to fit the chosen size and centered.
 * Doesn't use LVGL, so it also works before LVGL started.
 * @param[in] data the SVG document
 * @param[in] length the number of bytes in @a data
 * @param[in] choose_size chooses the size of the image, from 1 to 16367 pixels in each direction
 * @param[in] context passed to @a choose_size
 * @param[out] out_width the width of the image in pixels
 * @param[out] out_height the height of the image in pixels
 * @return the pixels, 4 bytes each (red, green, blue and alpha) without padding, to be freed with free(),
 * or NULL when the document can't be parsed, the size is out of range or there isn't enough memory
 */
uint8_t* lvgl_svg_rasterize_rgba(const char* data, size_t length, LvglSvgSizeFn choose_size, void* context, uint32_t* out_width, uint32_t* out_height);

/**
 * Rasterizes an SVG file into a square ARGB8888 draw buffer, scaled to fit and centered.
 * Reads the file, so it must not be called on the LVGL thread.
 * @param[in] path a file system path (not an LVGL drive path)
 * @param[in] size width and height in pixels
 * @return the draw buffer, to be freed with lv_draw_buf_destroy(), or NULL when the file can't be read or parsed
 */
lv_draw_buf_t* lvgl_svg_rasterize_file(const char* path, uint32_t size);

/**
 * Rasterizes SVG text that is drawn in shades of grey, with black, white and the shades between them replaced by a mix of two colours.
 * The document keeps its aspect ratio: it is scaled until it covers the whole image, and what doesn't fit is cut off evenly on both sides.
 * Doesn't use LVGL objects, so it can be called without the LVGL lock.
 * @param[in] data the SVG document, which should cover its whole canvas as parts without shapes get the colour of black
 * @param[in] length the number of bytes in @a data
 * @param[in] black the colour that replaces black
 * @param[in] white the colour that replaces white
 * @param[in] width the width of the image in pixels, from 1 to 16367
 * @param[in] height the height of the image in pixels, from 1 to 16367
 * @param[out] pixels the RGB565 pixels of the image, without padding between the rows
 * @return ERROR_NONE, ERROR_INVALID_ARGUMENT when the document can't be parsed or the size is out of range, or ERROR_OUT_OF_MEMORY
 */
error_t lvgl_svg_rasterize_cover_rgb565(const char* data, size_t length, lv_color_t black, lv_color_t white, uint32_t width, uint32_t height, uint16_t* pixels);

struct LvglSvgFitResult {
    /** The draw buffer, to be freed with lv_draw_buf_destroy() */
    lv_draw_buf_t* buffer;
    /** The size of the document in pixels */
    float document_width;
    float document_height;
    /** Pixels of the buffer per pixel of the document */
    float scale;
};

/**
 * Rasterizes an SVG file into an ARGB8888 draw buffer with the aspect ratio of the document, as large as fits in max_width x max_height.
 * The width is limited to 16367 pixels, the largest that an LVGL image header can describe.
 * Reads the file, so it must not be called on the LVGL thread.
 * @param[in] path a file system path (not an LVGL drive path)
 * @param[in] max_width the maximum width in pixels, from 1 to 32767
 * @param[in] max_height the maximum height in pixels, from 1 to 32767
 * @param[out] out_result the buffer and its geometry, set only on success
 * @return ERROR_NONE, ERROR_NOT_FOUND when the file can't be read, ERROR_INVALID_ARGUMENT when the document can't be parsed or a maximum is out of range, or ERROR_OUT_OF_MEMORY
 */
error_t lvgl_svg_rasterize_file_fit(const char* path, uint32_t max_width, uint32_t max_height, struct LvglSvgFitResult* out_result);

/**
 * Rasterizes a colour or a mono variant of an icon, from SVG text.
 * The preferred variant is used when it can be parsed, otherwise the other one.
 * @param[in] colour_data the colour variant, or NULL
 * @param[in] mono_data the mono variant, or NULL
 * @param[in] prefer_mono true on a mono theme
 * @param[out] out_is_mono true when the mono variant was rasterized, so the caller can tint it with the theme colour. Can be NULL.
 * @return the draw buffer, or NULL when neither variant exists or can be parsed
 */
lv_draw_buf_t* lvgl_svg_rasterize_variants(
    const char* colour_data, size_t colour_length,
    const char* mono_data, size_t mono_length,
    bool prefer_mono, uint32_t size, bool* out_is_mono
);

/**
 * Same as lvgl_svg_rasterize_variants(), for files. Reads files, so it must not be called on the LVGL thread.
 * @param[in] colour_path the colour variant or NULL, a file system path
 * @param[in] mono_path the mono variant or NULL, a file system path
 */
lv_draw_buf_t* lvgl_svg_rasterize_file_variants(
    const char* colour_path, const char* mono_path,
    bool prefer_mono, uint32_t size, bool* out_is_mono
);

/**
 * Rounds the corners of an ARGB8888 draw buffer by lowering the alpha of the pixels outside the corner arcs.
 * Does nothing when the radius is 0.
 * @param[in] draw_buf a square or rectangular ARGB8888 draw buffer
 * @param[in] radius the corner radius in pixels
 */
void lvgl_svg_round_corners(lv_draw_buf_t* draw_buf, uint32_t radius);

/**
 * Turns the pixels of an ARGB8888 draw buffer into shades of grey, keeping their alpha.
 * @param[in] draw_buf a square or rectangular ARGB8888 draw buffer
 */
void lvgl_svg_desaturate(lv_draw_buf_t* draw_buf);

#ifdef __cplusplus
}
#endif
