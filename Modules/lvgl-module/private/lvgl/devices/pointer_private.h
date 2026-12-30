// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Sets the function that is called for every touch or mouse indev that is added from now on, with the LVGL lock held.
 * @param[in] callback a function, or NULL for none
 */
void lvgl_pointer_set_added_callback(void (*callback)(lv_indev_t* indev));

/** Calls the function that was set with lvgl_pointer_set_added_callback(). Call while holding the LVGL lock. */
void lvgl_pointer_notify_added(lv_indev_t* indev);

#ifdef __cplusplus
}
#endif
