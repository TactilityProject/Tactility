// SPDX-License-Identifier: Apache-2.0
#include <lvgl/devices/mouse.h>
#include <lvgl/devices/pointer_private.h>
#include <lvgl/devices/device_context.h>
#include <lvgl/lvgl.h>
#include <lvgl/ui_assets.h>

#include <tactility/drivers/mouse.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <new>

struct LvglMouseCtx {
    // Position in the coordinate space of the display's current rotation
    int32_t x = 0;
    int32_t y = 0;
    lv_obj_t* cursor = nullptr;
    /** Some keyboards report a mouse that is never used, so the cursor is hidden until the mouse moves or a button is pressed */
    bool used = false;
    bool secondary_pressed = false;
};

constexpr auto* TAG = "LvglMouse";
constexpr uint8_t SECONDARY_BUTTON = 1;
constexpr int32_t MAX_WHEEL_STEPS = 10;

/** The focused widget of the default group, or nullptr when it is disabled */
static lv_obj_t* get_focused() {
    lv_group_t* group = lv_group_get_default();
    lv_obj_t* focused = group != nullptr ? lv_group_get_focused(group) : nullptr;
    if (focused == nullptr || lv_obj_has_state(focused, LV_STATE_DISABLED)) {
        return nullptr;
    }
    return focused;
}

/** The wheel scrolls and the secondary button goes back, like the arrow keys and Escape of a keyboard */
static void send_keys(LvglMouseCtx* ctx, struct Device* device, lv_display_t* display) {
    int32_t wheel = 0;
    mouse_read_wheel(device, &wheel);
    bool secondary = false;
    if (mouse_get_button_count(device) > SECONDARY_BUTTON) {
        mouse_get_button_pressed(device, SECONDARY_BUTTON, &secondary);
    }
    const bool secondary_clicked = secondary && !ctx->secondary_pressed;
    ctx->secondary_pressed = secondary;
    if (wheel == 0 && !secondary_clicked) {
        return;
    }

    lv_display_trigger_activity(display);
    if (secondary_clicked) {
        lv_obj_t* focused = get_focused();
        if (focused != nullptr) {
            uint32_t key = LV_KEY_ESC;
            lv_obj_send_event(focused, LV_EVENT_KEY, &key);
        }
        // Escape can close the window of the focused widget
        return;
    }
    uint32_t key = wheel > 0 ? LV_KEY_UP : LV_KEY_DOWN;
    const int32_t steps = std::min(std::abs(wheel), MAX_WHEEL_STEPS);
    for (int32_t i = 0; i < steps; i++) {
        // A step can move the focus to another widget
        lv_obj_t* focused = get_focused();
        if (focused == nullptr) {
            return;
        }
        lv_obj_send_event(focused, LV_EVENT_KEY, &key);
    }
}

static inline int32_t clamp(int32_t value, int32_t min_value, int32_t max_value) {
    if (value < min_value) return min_value;
    if (value > max_value) return max_value;
    return value;
}

static void lvgl_mouse_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
    auto* ctx = static_cast<LvglMouseCtx*>(wrapper->context);

    int32_t dx = 0;
    int32_t dy = 0;
    mouse_read_delta(wrapper->device, &dx, &dy);
    bool pressed = false;
    mouse_get_button_pressed(wrapper->device, 0, &pressed);

    lv_display_t* display = lv_indev_get_display(indev);
    if (display == nullptr) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    send_keys(ctx, wrapper->device, display);

    if (!ctx->used) {
        if (dx == 0 && dy == 0 && !pressed) {
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
        ctx->used = true;
        if (ctx->cursor != nullptr) {
            lv_obj_set_hidden(ctx->cursor, false);
        }
    }

    int32_t width = lv_display_get_horizontal_resolution(display);
    int32_t height = lv_display_get_vertical_resolution(display);
    ctx->x = clamp(ctx->x + dx, 0, width - 1);
    ctx->y = clamp(ctx->y + dy, 0, height - 1);

    int32_t original_width = lv_display_get_original_horizontal_resolution(display);
    int32_t original_height = lv_display_get_original_vertical_resolution(display);
    switch (lv_display_get_rotation(display)) {
        case LV_DISPLAY_ROTATION_90:
            data->point.x = static_cast<lv_coord_t>(ctx->y);
            data->point.y = static_cast<lv_coord_t>(original_height - ctx->x - 1);
            break;
        case LV_DISPLAY_ROTATION_180:
            data->point.x = static_cast<lv_coord_t>(original_width - ctx->x - 1);
            data->point.y = static_cast<lv_coord_t>(original_height - ctx->y - 1);
            break;
        case LV_DISPLAY_ROTATION_270:
            data->point.x = static_cast<lv_coord_t>(original_width - ctx->y - 1);
            data->point.y = static_cast<lv_coord_t>(ctx->x);
            break;
        default:
            data->point.x = static_cast<lv_coord_t>(ctx->x);
            data->point.y = static_cast<lv_coord_t>(ctx->y);
            break;
    }
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;

    if (dx != 0 || dy != 0 || pressed) {
        lv_display_trigger_activity(display);
    }
}

extern "C" {

static std::atomic<bool> cursor_requested { false };

/** Rasterizes the cursor image once and shows it on every mouse */
static void load_cursor(void* context) {
    (void)context;
    lvgl_lock();
    if (!lvgl_ui_assets_load_cursor()) {
        LOG_E(TAG, "Failed to load the cursor image");
        // A mouse that connects later tries again
        cursor_requested = false;
    } else if (lv_is_initialized()) {
        for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr; indev = lv_indev_get_next(indev)) {
            if (lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER || lv_indev_get_read_cb(indev) != lvgl_mouse_read_cb) {
                continue;
            }
            auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
            auto* ctx = static_cast<LvglMouseCtx*>(wrapper->context);
            if (ctx->cursor != nullptr) {
                lv_image_set_src(ctx->cursor, lvgl_get_cursor_image());
            }
        }
    }
    lvgl_unlock();
}

error_t lvgl_mouse_add(struct Device* device, lv_display_t* display, lv_indev_t** out_indev) {
    if (device == nullptr || out_indev == nullptr) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (device_get_type(device) != &MOUSE_TYPE) {
        return ERROR_INVALID_ARGUMENT;
    }

    lv_indev_t* existing = lvgl_mouse_find_by_device(device);
    if (existing != nullptr) {
        *out_indev = existing;
        return ERROR_NONE;
    }

    auto* ctx = new(std::nothrow) LvglMouseCtx();
    if (ctx == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    auto* wrapper = new(std::nothrow) LvglDeviceContext(ctx);
    if (wrapper == nullptr) {
        delete ctx;
        return ERROR_OUT_OF_MEMORY;
    }
    wrapper->bind(device);

    lv_indev_t* indev = lv_indev_create();
    if (indev == nullptr) {
        delete wrapper;
        return ERROR_OUT_OF_MEMORY;
    }

    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, lvgl_mouse_read_cb);
    lv_indev_set_driver_data(indev, wrapper);
    if (display != nullptr) {
        lv_indev_set_display(indev, display);
        ctx->x = lv_display_get_horizontal_resolution(display) / 2;
        ctx->y = lv_display_get_vertical_resolution(display) / 2;
    }

    ctx->cursor = lv_image_create(lv_layer_sys());
    if (ctx->cursor != nullptr) {
        lv_obj_set_clickable(ctx->cursor, false);
        lv_obj_set_hidden(ctx->cursor, true);
        // The image is made on the file operations task the first time, so a mouse that connects doesn't stall the display
        const lv_image_dsc_t* image = lvgl_get_cursor_image();
        if (image != nullptr) {
            lv_image_set_src(ctx->cursor, image);
        } else if (!cursor_requested.exchange(true) && file_ops_queue(load_cursor, nullptr, nullptr) != ERROR_NONE) {
            cursor_requested = false;
        }
        lv_indev_set_cursor(indev, ctx->cursor);
    }

    *out_indev = indev;
    lvgl_pointer_notify_added(indev);
    return ERROR_NONE;
}

void lvgl_mouse_remove(lv_indev_t* indev) {
    if (indev == nullptr) {
        return;
    }

    auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
    auto* ctx = static_cast<LvglMouseCtx*>(wrapper->context);
    if (ctx->cursor != nullptr) {
        lv_obj_delete(ctx->cursor);
    }
    lv_indev_delete(indev);
    delete wrapper;
}

lv_indev_t* lvgl_mouse_find_by_device(struct Device* device) {
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr; indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER || lv_indev_get_read_cb(indev) != lvgl_mouse_read_cb) {
            continue;
        }
        auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
        if (wrapper != nullptr && wrapper->device == device) {
            return indev;
        }
    }
    return nullptr;
}

} // extern "C"
