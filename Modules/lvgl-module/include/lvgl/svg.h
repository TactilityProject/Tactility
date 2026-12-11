// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>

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
 * @param[in] size width and height in pixels, from 1 to 32767
 * @return the draw buffer, to be freed with lv_draw_buf_destroy(), or NULL when the document can't be parsed or the size is out of range
 */
lv_draw_buf_t* lvgl_svg_rasterize_data(const char* data, size_t length, uint32_t size);

/**
 * Rasterizes an SVG file into a square ARGB8888 draw buffer, scaled to fit and centered.
 * Reads the file, so it must not be called on the LVGL thread.
 * @param[in] path a file system path (not an LVGL drive path)
 * @param[in] size width and height in pixels
 * @return the draw buffer, to be freed with lv_draw_buf_destroy(), or NULL when the file can't be read or parsed
 */
lv_draw_buf_t* lvgl_svg_rasterize_file(const char* path, uint32_t size);

/**
 * Rasterizes an SVG file into an ARGB8888 draw buffer with the aspect ratio of the document, as large as fits in max_width x max_height.
 * Reads the file, so it must not be called on the LVGL thread.
 * @param[in] path a file system path (not an LVGL drive path)
 * @param[in] max_width the maximum width in pixels, from 1 to 32767
 * @param[in] max_height the maximum height in pixels, from 1 to 32767
 * @param[out] out_width the width of the document in pixels, or NULL
 * @param[out] out_height the height of the document in pixels, or NULL
 * @return the draw buffer, to be freed with lv_draw_buf_destroy(), or NULL when the file can't be read or parsed
 */
lv_draw_buf_t* lvgl_svg_rasterize_file_fit(const char* path, uint32_t max_width, uint32_t max_height, float* out_width, float* out_height);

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

#ifdef __cplusplus
}
#endif
