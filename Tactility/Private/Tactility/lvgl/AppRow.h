#pragma once

#include <lvgl.h>

namespace tt::lvgl {

/**
 * Adds a button with the icon and the name of an app to a list. The icon is a copy that is deleted along with it.
 * @param[in] list the list, or the container that holds the list items
 * @param[in] iconSize in pixels
 * @warning Caller must hold the LVGL lock.
 */
lv_obj_t* createAppRow(lv_obj_t* list, const char* appId, const char* name, int32_t iconSize);

}
