#include "tab5_keyboard_lvgl_rotation.h"

#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/log.h>

#include <lvgl/lvgl.h>
#include <lvgl.h>

#define TAG "Tab5"

static lv_display_rotation_t saved_rotation = LV_DISPLAY_ROTATION_0;
static bool rotation_override_active = false;
static EventSubscription* device_subscription = nullptr;

static void apply_rotation(bool attached) {
    lvgl_lock();

    auto* display = lv_display_get_default();
    if (display == nullptr) {
        lvgl_unlock();
        return;
    }

    if (attached) {
        if (lv_display_get_rotation(display) != LV_DISPLAY_ROTATION_90) {
            saved_rotation = lv_display_get_rotation(display);
            rotation_override_active = true;
            lv_display_set_rotation(display, LV_DISPLAY_ROTATION_90);
        }
    } else if (rotation_override_active) {
        // Ownership of the rotation ends here regardless - only restore it if the display is
        // still at what we set it to (the user may have changed it manually while attached).
        if (lv_display_get_rotation(display) == LV_DISPLAY_ROTATION_90) {
            lv_display_set_rotation(display, saved_rotation);
        }
        rotation_override_active = false;
    }

    lvgl_unlock();
}

static void on_device_event(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (!device_is_compatible(device, "m5stack,tab5-keyboard")) {
        return;
    }
    if (event == DEVICE_EVENT_STARTED) {
        apply_rotation(true);
    } else if (event == DEVICE_EVENT_STOPPED) {
        apply_rotation(false);
    }
}

void tab5_keyboard_lvgl_rotation_start() {
    rotation_override_active = false;
    if (event_subscribe_callback(device_event_channel(), nullptr, on_device_event, nullptr, &device_subscription) != ERROR_NONE) {
        LOG_E(TAG, "Failed to subscribe to device events");
    }
}

void tab5_keyboard_lvgl_rotation_stop() {
    if (device_subscription != nullptr) {
        event_unsubscribe(device_subscription);
        device_subscription = nullptr;
    }
    apply_rotation(false);
}
