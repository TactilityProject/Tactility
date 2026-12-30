// SPDX-License-Identifier: Apache-2.0
#include <lvgl_window_manager/window_manager.h>

#include "system_bars_internal.h"
#include "window_manager_internal.h"

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/toolbar.h>
#include <lvgl/widgets/toolbar_private.h>

#include <cstdint>

static void on_close_pressed(lv_event_t* event) {
    app_event_emit_close(static_cast<AppInstanceId>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event))));
}

static void on_maximize_pressed(lv_event_t* event) {
    lv_obj_t* button = lv_event_get_current_target_obj(event);
    window_manager_toggle_maximized_locked(button);
    lv_label_set_text(lv_obj_get_child(button, 0), window_manager_is_maximized_locked(button) ? LVGL_ICON_SHARED_FILTER_NONE : LVGL_ICON_SHARED_CROP_SQUARE);
}

/** How far the pointer moves before the window follows, so a tap doesn't move it */
constexpr int32_t DRAG_THRESHOLD_DP = 6;

/** Moves a window by its toolbar. Guarded by the LVGL lock. */
struct Drag {
    lv_obj_t* window;
    /** The input device that pressed the toolbar last. The window doesn't follow others. */
    const lv_indev_t* indev;
    lv_point_t press;
    /** The position of the window when the toolbar was pressed */
    lv_point_t origin;
    bool moving;
};

static Drag drag;

static bool get_pointer(lv_event_t* event, lv_point_t* out_point) {
    lv_indev_t* indev = lv_event_get_indev(event);
    if (indev == nullptr || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
        return false;
    }
    lv_indev_get_point(indev, out_point);
    return true;
}

/** Tabs that don't fit scroll when they're dragged */
static bool can_scroll(lv_obj_t* obj, const lv_obj_t* window) {
    for (; obj != nullptr && obj != window; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_is_scrollable(obj) && (lv_obj_get_scroll_left(obj) > 0 || lv_obj_get_scroll_right(obj) > 0)) {
            return true;
        }
    }
    return false;
}

static void on_toolbar_pressed(lv_event_t* event) {
    lv_point_t point;
    drag = {};
    if (get_pointer(event, &point) && !system_bars_is_swipe_zone_on_window(point)) {
        lv_obj_t* obj = lv_event_get_current_target_obj(event);
        lv_obj_t* window = window_manager_find_movable_locked(obj);
        if (window != nullptr && !can_scroll(obj, window)) {
            drag = { window, lv_event_get_indev(event), point, { lv_obj_get_style_x(window, LV_PART_MAIN), lv_obj_get_style_y(window, LV_PART_MAIN) }, false };
        }
    }
}

static void on_toolbar_pressing(lv_event_t* event) {
    lv_point_t point;
    // The window can be built again while the toolbar of the old one is pressed
    if (drag.window == nullptr || drag.indev != lv_event_get_indev(event) || !get_pointer(event, &point) || window_manager_find_movable_locked(lv_event_get_current_target_obj(event)) != drag.window) {
        return;
    }
    const int32_t dx = point.x - drag.press.x;
    const int32_t dy = point.y - drag.press.y;
    drag.moving |= LV_ABS(dx) + LV_ABS(dy) > LV_DPX(DRAG_THRESHOLD_DP);
    if (drag.moving) {
        window_manager_move_locked(drag.window, drag.origin.x + dx, drag.origin.y + dy);
    }
}

static void on_button_released(lv_event_t* event) {
    if (drag.moving && drag.indev == lv_event_get_indev(event)) {
        // The button isn't clicked at the end of a drag
        lv_indev_reset(lv_event_get_indev(event), nullptr);
    }
}

static void add_drag_callbacks(lv_obj_t* obj) {
    lv_obj_add_event_cb(obj, on_toolbar_pressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(obj, on_toolbar_pressing, LV_EVENT_PRESSING, nullptr);
}

/** The buttons can take the whole toolbar, e.g. with a path bar, so the window also moves by them */
static void add_button_drag_callbacks(lv_obj_t* child) {
    // There is no child when a widget gets another parent
    if (child != nullptr && lv_obj_has_class(child, &lv_button_class)) {
        add_drag_callbacks(child);
        lv_obj_add_event_cb(child, on_button_released, LV_EVENT_RELEASED, nullptr);
    }
}

static void on_toolbar_child_created(lv_event_t* event) {
    add_button_drag_callbacks(static_cast<lv_obj_t*>(lv_event_get_param(event)));
}

static lv_obj_t* create_toolbar(lv_obj_t* parent, AppInstanceId app_instance_id, const char* title) {
    lv_obj_t* toolbar = lvgl_toolbar_create_base(parent, title);
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, on_close_pressed, reinterpret_cast<void*>(static_cast<uintptr_t>(app_instance_id)));
    add_drag_callbacks(toolbar);
    for (uint32_t i = 0; i < lv_obj_get_child_count(toolbar); i++) {
        add_button_drag_callbacks(lv_obj_get_child(toolbar, static_cast<int32_t>(i)));
    }
    lv_obj_add_event_cb(toolbar, on_toolbar_child_created, LV_EVENT_CHILD_CREATED, nullptr);
    return toolbar;
}

static void add_window_buttons(lv_obj_t* toolbar, bool maximized, SystemBarsPage* page) {
    if (window_manager_get_mode() != WINDOW_MODE_STACKED) {
        return;
    }
    lvgl_toolbar_add_window_button(toolbar, maximized ? LVGL_ICON_SHARED_FILTER_NONE : LVGL_ICON_SHARED_CROP_SQUARE, on_maximize_pressed, nullptr);
    if (page != nullptr) {
        lv_obj_t* main = lvgl_toolbar_add_page_button(toolbar, "");
        lv_obj_t* previous = lvgl_toolbar_add_page_button(toolbar, LVGL_ICON_SHARED_KEYBOARD_ARROW_UP);
        lv_obj_t* next = lvgl_toolbar_add_page_button(toolbar, LVGL_ICON_SHARED_KEYBOARD_ARROW_DOWN);
        system_bars_set_header_buttons(page, main, previous, next);
    }
}

lv_obj_t* window_manager_title_bar_create(lv_obj_t* parent, AppInstanceId app_instance_id, SystemBarsPage* page) {
    AppId app_id;
    AppManifest manifest;
    const bool found = app_manager_get_app_id(app_instance_id, app_id, sizeof(app_id)) == ERROR_NONE && app_manager_find_manifest(app_id, &manifest) == ERROR_NONE;
    // The keys are for the app, which doesn't know this toolbar
    lv_group_t* default_group = lv_group_get_default();
    lv_group_set_default(nullptr);
    lv_obj_t* toolbar = create_toolbar(parent, app_instance_id, found ? manifest.name : "");
    // A window that is restored later starts maximized
    add_window_buttons(toolbar, true, page);
    lv_group_set_default(default_group);
    return toolbar;
}

static void on_header_child_created(lv_event_t* event);

/** Lets the window move by the containers and buttons in a header, also those that are added later */
static void add_header_drag_callbacks(lv_obj_t* obj) {
    add_drag_callbacks(obj);
    lv_obj_add_event_cb(obj, on_button_released, LV_EVENT_RELEASED, nullptr);
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        add_header_drag_callbacks(lv_obj_get_child(obj, static_cast<int32_t>(i)));
    }
    lv_obj_add_event_cb(obj, on_header_child_created, LV_EVENT_CHILD_CREATED, nullptr);
}

static void on_header_child_created(lv_event_t* event) {
    auto* child = static_cast<lv_obj_t*>(lv_event_get_param(event));
    // The event bubbles to all parents, and has no child when a widget gets another parent
    if (child != nullptr && lv_obj_get_parent(child) == lv_event_get_current_target_obj(event)) {
        add_header_drag_callbacks(child);
    }
}

/** Adds a button with the color of the close button */
static lv_obj_t* add_header_button(lv_obj_t* parent, const lv_obj_t* close_button, const char* icon) {
    lv_obj_t* button = lvgl_icon_button_create(parent);
    lv_obj_t* label = lv_label_create(button);
    lv_obj_set_style_text_font(label, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(label, icon);
    lv_obj_center(label);
    lv_obj_t* close_icon = lv_obj_get_child(close_button, 0);
    lv_style_value_t color;
    if (close_icon != nullptr && lv_obj_get_local_style_prop(close_icon, LV_STYLE_TEXT_COLOR, &color, LV_STATE_DEFAULT) == LV_STYLE_RES_FOUND) {
        lv_obj_set_style_text_color(label, color.color, LV_STATE_DEFAULT);
    }
    return button;
}

/** Adds the buttons of the page at the end of a header */
static void add_header_page_buttons(lv_obj_t* header, const lv_obj_t* close_button, SystemBarsPage* page) {
    lv_obj_t* parent = header;
    // The buttons are in the grid navigation group of the header when it is one, and in their own group otherwise
    if (lv_obj_get_parent(close_button) != header) {
        parent = lv_obj_create(header);
        lv_obj_remove_style_all(parent);
        lv_obj_set_size(parent, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_ROW);
    }
    lv_obj_t* main = add_header_button(parent, close_button, "");
    lv_obj_t* previous = add_header_button(parent, close_button, LVGL_ICON_SHARED_KEYBOARD_ARROW_UP);
    lv_obj_t* next = add_header_button(parent, close_button, LVGL_ICON_SHARED_KEYBOARD_ARROW_DOWN);
    if (parent != header) {
        lvgl_grid_navigation_add(parent);
    }
    system_bars_set_header_buttons(page, main, previous, next);
}

extern "C" lv_obj_t* window_manager_toolbar_create(lv_obj_t* parent, AppInstanceId app_instance_id, const char* title) {
    lv_obj_t* toolbar = create_toolbar(parent, app_instance_id, title);
    window_manager_use_header_locked(toolbar);
    add_window_buttons(toolbar, window_manager_is_maximized_locked(toolbar), window_manager_find_page_locked(toolbar));
    return toolbar;
}

extern "C" void window_manager_set_header(lv_obj_t* header, lv_obj_t* close_button) {
    window_manager_use_header_locked(header);
    if (window_manager_get_mode() == WINDOW_MODE_STACKED) {
        lv_obj_t* button = add_header_button(lv_obj_get_parent(close_button), close_button, window_manager_is_maximized_locked(header) ? LVGL_ICON_SHARED_FILTER_NONE : LVGL_ICON_SHARED_CROP_SQUARE);
        lv_obj_move_to_index(button, lv_obj_get_index(close_button) + 1);
        lv_obj_add_event_cb(button, on_maximize_pressed, LV_EVENT_SHORT_CLICKED, nullptr);
        SystemBarsPage* page = window_manager_find_page_locked(header);
        if (page != nullptr) {
            add_header_page_buttons(header, close_button, page);
        }
    }
    add_header_drag_callbacks(header);
}
