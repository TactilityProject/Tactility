// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Creates a toolbar without a navigation action.
 * Its close button does nothing until lvgl_toolbar_set_nav_action() is called.
 */
lv_obj_t* lvgl_toolbar_create_base(lv_obj_t* parent, const char* title);

#ifdef __cplusplus
}
#endif
