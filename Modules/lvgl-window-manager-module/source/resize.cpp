// SPDX-License-Identifier: Apache-2.0
#include "system_bars_internal.h"
#include "window_manager_internal.h"

#include <algorithm>
#include <iterator>

constexpr int32_t MIN_WIDTH_DP = 260;
constexpr int32_t MIN_HEIGHT_DP = 160;
/** Presses this close to the end of an edge also move the edge next to it */
constexpr int32_t CORNER_SIZE_DP = 32;
constexpr int32_t LINE_WIDTH_DP = 3;

/**
 * Resizes the window whose edge is pressed. While it's dragged only an outline follows the pointer, as redrawing
 * the window and what is below it for every step is slow. Guarded by the LVGL lock.
 */
struct Resize {
    lv_obj_t* window;
    /** The input device that pressed the edge. Others don't affect the resize, until they press a window. */
    lv_indev_t* indev;
    lv_point_t press;
    /** Relative to the area for windows, like all areas here */
    lv_area_t start;
    lv_area_t area;
    bool left;
    bool top;
    bool right;
    bool bottom;
    /** The outline. NULL until the pointer moves. */
    lv_obj_t* lines[4];
};

static Resize resize;

static void on_indev_deleted(lv_event_t* event);

static void end_resize() {
    if (resize.indev != nullptr) {
        lv_indev_remove_event_cb_with_user_data(resize.indev, on_indev_deleted, nullptr);
    }
    for (lv_obj_t* line : resize.lines) {
        if (line != nullptr) {
            lv_obj_delete(line);
        }
    }
    resize = {};
}

// A mouse that is unplugged doesn't release the window
static void on_indev_deleted(lv_event_t* /*event*/) {
    end_resize();
}

static bool is_resize_event(lv_event_t* event) {
    return resize.window == lv_event_get_current_target_obj(event) && resize.indev == lv_event_get_indev(event);
}

static void show_outline() {
    if (resize.lines[0] == nullptr) {
        for (lv_obj_t*& line : resize.lines) {
            line = lv_obj_create(lv_obj_get_parent(resize.window));
            lv_obj_remove_style_all(line);
            lv_obj_set_ignore_layout(line, true);
            lv_obj_set_clickable(line, false);
            lv_obj_set_style_bg_color(line, lv_theme_get_color_primary(line), LV_STATE_DEFAULT);
            lv_obj_set_style_bg_opa(line, LV_OPA_COVER, LV_STATE_DEFAULT);
        }
    }
    const lv_area_t& area = resize.area;
    const int32_t width = lv_area_get_width(&area);
    const int32_t height = lv_area_get_height(&area);
    const int32_t line_width = LV_DPX(LINE_WIDTH_DP);
    const struct { int32_t x, y, width, height; } places[] = {
        { area.x1, area.y1, width, line_width },
        { area.x1, area.y2 - line_width + 1, width, line_width },
        { area.x1, area.y1, line_width, height },
        { area.x2 - line_width + 1, area.y1, line_width, height },
    };
    for (size_t i = 0; i < std::size(places); i++) {
        lv_obj_set_pos(resize.lines[i], places[i].x, places[i].y);
        lv_obj_set_size(resize.lines[i], places[i].width, places[i].height);
    }
}

static void on_pressed(lv_event_t* event) {
    lv_obj_t* window = lv_event_get_current_target_obj(event);
    lv_indev_t* indev = lv_event_get_indev(event);
    end_resize();
    if (lv_event_get_target_obj(event) != window || window_manager_find_movable_locked(window) == nullptr ||
        indev == nullptr || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    if (system_bars_is_swipe_zone_on_window(point)) {
        return;
    }
    lv_area_t coords;
    lv_obj_get_coords(window, &coords);
    const int32_t border = lv_obj_get_style_border_width(window, LV_PART_MAIN);
    const bool on_left = point.x < coords.x1 + border;
    const bool on_right = point.x > coords.x2 - border;
    const bool on_top = point.y < coords.y1 + border;
    const bool on_bottom = point.y > coords.y2 - border;
    if (!on_left && !on_right && !on_top && !on_bottom) {
        return;
    }
    const int32_t corner = LV_DPX(CORNER_SIZE_DP);
    resize.window = window;
    resize.indev = indev;
    lv_indev_add_event_cb(indev, on_indev_deleted, LV_EVENT_DELETE, nullptr);
    resize.press = point;
    resize.left = on_left || (!on_right && point.x < coords.x1 + corner);
    resize.right = !resize.left && point.x > coords.x2 - corner;
    resize.top = on_top || (!on_bottom && point.y < coords.y1 + corner);
    resize.bottom = !resize.top && point.y > coords.y2 - corner;
    const int32_t x = lv_obj_get_style_x(window, LV_PART_MAIN);
    const int32_t y = lv_obj_get_style_y(window, LV_PART_MAIN);
    resize.start = { x, y, x + lv_area_get_width(&coords) - 1, y + lv_area_get_height(&coords) - 1 };
    resize.area = resize.start;
}

static void on_pressing(lv_event_t* event) {
    if (!is_resize_event(event)) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(lv_event_get_indev(event), &point);
    const int32_t dx = point.x - resize.press.x;
    const int32_t dy = point.y - resize.press.y;
    if (resize.lines[0] == nullptr && dx == 0 && dy == 0) {
        return;
    }
    const lv_obj_t* container = lv_obj_get_parent(resize.window);
    const int32_t area_width = lv_obj_get_content_width(container);
    const int32_t area_height = lv_obj_get_content_height(container);
    const lv_area_t& start = resize.start;
    // A window that is smaller already, on a small display, doesn't grow by pressing it
    const int32_t min_width = std::min({ LV_DPX(MIN_WIDTH_DP), area_width, lv_area_get_width(&start) });
    const int32_t min_height = std::min({ LV_DPX(MIN_HEIGHT_DP), area_height, lv_area_get_height(&start) });
    // Edges that are out of view already can stay there
    if (resize.left) {
        resize.area.x1 = std::clamp(start.x1 + dx, std::min<int32_t>(start.x1, 0), start.x2 - min_width + 1);
    } else if (resize.right) {
        resize.area.x2 = std::clamp(start.x2 + dx, start.x1 + min_width - 1, std::max(start.x2, area_width - 1));
    }
    if (resize.top) {
        resize.area.y1 = std::clamp(start.y1 + dy, std::min<int32_t>(start.y1, 0), start.y2 - min_height + 1);
    } else if (resize.bottom) {
        resize.area.y2 = std::clamp(start.y2 + dy, start.y1 + min_height - 1, std::max(start.y2, area_height - 1));
    }
    show_outline();
}

static void on_released(lv_event_t* event) {
    if (!is_resize_event(event)) {
        return;
    }
    const Resize done = resize;
    end_resize();
    // The window can be maximized meanwhile, e.g. by another pointer
    if (done.lines[0] != nullptr && window_manager_find_movable_locked(done.window) != nullptr) {
        window_manager_resize_locked(done.window, &done.area);
    }
}

static void on_deleted(lv_event_t* event) {
    if (resize.window == lv_event_get_current_target_obj(event)) {
        end_resize();
    }
}

void window_manager_resize_add(lv_obj_t* window) {
    lv_obj_add_event_cb(window, on_pressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(window, on_pressing, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(window, on_released, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(window, on_released, LV_EVENT_PRESS_LOST, nullptr);
    lv_obj_add_event_cb(window, on_deleted, LV_EVENT_DELETE, nullptr);
}
