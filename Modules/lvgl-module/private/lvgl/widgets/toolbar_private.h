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

/**
 * Adds a button for the window between the close button and the title. It isn't an action, so lvgl_toolbar_clear_actions() keeps it.
 * @param[in] icon a shared icon (see lvgl/icons/shared.h)
 * @return the button, whose first child is the label with the icon
 */
lv_obj_t* lvgl_toolbar_add_window_button(lv_obj_t* obj, const char* icon, lv_event_cb_t callback, void* user_data);

/**
 * Adds a button between the title and the actions. It isn't an action, so lvgl_toolbar_clear_actions() keeps it.
 * Add the window buttons first.
 * @param[in] icon a shared icon (see lvgl/icons/shared.h)
 * @return the button, whose first child is the label with the icon
 */
lv_obj_t* lvgl_toolbar_add_page_button(lv_obj_t* obj, const char* icon);

#ifdef __cplusplus
}
#endif
