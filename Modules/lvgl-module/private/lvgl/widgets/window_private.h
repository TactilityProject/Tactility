// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The root widget of a window. The theme gives it a border, which has the primary color while it has LV_STATE_CHECKED. */
lv_obj_t* lvgl_window_create(lv_obj_t* parent);

#ifdef __cplusplus
}
#endif
