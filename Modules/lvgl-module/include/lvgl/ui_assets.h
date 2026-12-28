// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief SVG documents of the user interface images.
 * The documents must stay valid forever.
 */
struct LvglUiAssets {
    const char* cursor_svg;
    size_t cursor_svg_length;
};

/**
 * @brief Sets the documents that the images are made from.
 * @param[in] assets the documents, copied by reference
 */
void lvgl_ui_assets_configure(const struct LvglUiAssets* assets);

/**
 * @brief Rasterizes the spinner image once, at the size that fits the default text size.
 * The image is kept in external RAM when available and is never freed.
 * Call it with the LVGL lock held, after the fonts are loaded.
 * @param[in] svg the SVG document
 * @param[in] length the number of bytes in @a svg
 * @return false when the document can't be rasterized
 */
bool lvgl_ui_assets_load_spinner(const char* svg, size_t length);

/**
 * @brief Rasterizes the mouse cursor image once, at the size that fits the default text size.
 * The image is kept in external RAM when available and is never freed.
 * Call it with the LVGL lock held.
 * @return false when the cursor document isn't configured or can't be rasterized
 */
bool lvgl_ui_assets_load_cursor(void);

/**
 * @brief Gets the spinner image.
 * @return an image for lv_image_set_src(), or NULL when it wasn't loaded
 */
const lv_image_dsc_t* lvgl_get_spinner_image(void);

/**
 * @brief Gets the mouse cursor image.
 * @return an image for lv_image_set_src(), or NULL when it wasn't loaded
 */
const lv_image_dsc_t* lvgl_get_cursor_image(void);

#ifdef __cplusplus
}
#endif
