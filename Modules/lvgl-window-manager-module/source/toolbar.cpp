// SPDX-License-Identifier: Apache-2.0
#include <lvgl_window_manager/window_manager.h>

#include <app/event.h>
#include <lvgl/widgets/toolbar.h>
#include <lvgl/widgets/toolbar_private.h>

#include <cstdint>

static void on_close_pressed(lv_event_t* event) {
    app_event_emit_close(static_cast<AppInstanceId>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event))));
}

extern "C" lv_obj_t* window_manager_toolbar_create(lv_obj_t* parent, AppInstanceId app_instance_id, const char* title) {
    lv_obj_t* toolbar = lvgl_toolbar_create_base(parent, title);
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, on_close_pressed, reinterpret_cast<void*>(static_cast<uintptr_t>(app_instance_id)));
    return toolbar;
}
