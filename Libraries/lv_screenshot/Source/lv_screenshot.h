#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LV_100ASK_SCREENSHOT_SV_BMP = 0,
    LV_100ASK_SCREENSHOT_SV_PNG = 1,
    LV_100ASK_SCREENSHOT_SV_LAST
} lv_100ask_screenshot_sv_t;

/**
 * Writes an image to a file. It doesn't use widgets or the file system of LVGL, so it doesn't need the LVGL lock.
 * @param[in,out] snapshot an RGB888 image, whose data can be changed
 * @param[in] screenshot_sv the file type
 * @param[in] filename the path of the file
 */
bool lv_screenshot_save(lv_draw_buf_t* snapshot, lv_100ask_screenshot_sv_t screenshot_sv, const char* filename);

#ifdef __cplusplus
} /*extern "C"*/
#endif
