// SPDX-License-Identifier: Apache-2.0
#include <lvgl/ui_assets.h>
#include <lvgl/fonts.h>
#include <lvgl/svg.h>

#include <lvgl.h>

static struct LvglUiAssets ui_assets;
static lv_draw_buf_t* spinner_image = NULL;
static lv_draw_buf_t* cursor_image = NULL;

void lvgl_ui_assets_configure(const struct LvglUiAssets* assets) {
    ui_assets = *assets;
}

/** LVGL allocates draw buffers in external RAM when available */
static lv_draw_buf_t* rasterize(const char* svg, size_t length) {
    const uint32_t size = lvgl_get_text_font_height(FONT_SIZE_DEFAULT) * 3 / 2;
    return lvgl_svg_rasterize_data(svg, length, size > 0 ? size : 1);
}

bool lvgl_ui_assets_load_spinner(const char* svg, size_t length) {
    if (spinner_image == NULL) {
        spinner_image = rasterize(svg, length);
    }
    return spinner_image != NULL;
}

bool lvgl_ui_assets_load_cursor(void) {
    if (cursor_image == NULL && ui_assets.cursor_svg != NULL) {
        cursor_image = rasterize(ui_assets.cursor_svg, ui_assets.cursor_svg_length);
    }
    return cursor_image != NULL;
}

const lv_image_dsc_t* lvgl_get_spinner_image(void) {
    return (const lv_image_dsc_t*)spinner_image;
}

const lv_image_dsc_t* lvgl_get_cursor_image(void) {
    return (const lv_image_dsc_t*)cursor_image;
}
