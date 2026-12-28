// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/display.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#include <atomic>

#define DISPLAY_DRIVER_API(driver) ((struct DisplayApi*)driver->api)

static std::atomic<const DisplayHook*> display_hook { nullptr };

extern "C" {

void display_set_hook(const DisplayHook* hook) {
    display_hook.store(hook, std::memory_order_release);
}

bool display_has_capability(struct Device* device, uint32_t capability) {
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->has_capability != nullptr) {
        const DeviceCall call(device);
        if (call.error != ERROR_NONE) return false;
        return api->has_capability(device, capability);
    }
    return (api->capabilities & capability) == capability;
}

error_t display_reset(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->reset(device);
}

error_t display_init(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->init(device);
}

error_t display_draw_bitmap(Device* device, int32_t x_start, int32_t y_start, int32_t x_end, int32_t y_end, const void* color_data) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (hook != nullptr && hook->on_draw_bitmap != nullptr) {
        hook->on_draw_bitmap(device, x_start, y_start, x_end, y_end, color_data);
    }
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->draw_bitmap(device, x_start, y_start, x_end, y_end, color_data);
}

error_t display_clear(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->clear == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    const error_t error = api->clear(device);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_clear != nullptr) {
        hook->on_clear(device);
    }
    return error;
}

error_t display_refresh(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->refresh == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    const error_t error = api->refresh(device);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_refresh != nullptr) {
        hook->on_refresh(device);
    }
    return error;
}

error_t display_mirror(Device* device, bool x_axis, bool y_axis) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const error_t error = DISPLAY_DRIVER_API(driver)->mirror(device, x_axis, y_axis);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_mirror != nullptr) {
        hook->on_mirror(device, x_axis, y_axis);
    }
    return error;
}

error_t display_swap_xy(Device* device, bool swap_axes) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const error_t error = DISPLAY_DRIVER_API(driver)->swap_xy(device, swap_axes);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_swap_xy != nullptr) {
        hook->on_swap_xy(device, swap_axes);
    }
    return error;
}

bool display_get_swap_xy(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->get_swap_xy(device);
}

bool display_get_mirror_x(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->get_mirror_x(device);
}

bool display_get_mirror_y(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->get_mirror_y(device);
}

error_t display_set_gap(Device* device, int32_t x_gap, int32_t y_gap) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const error_t error = DISPLAY_DRIVER_API(driver)->set_gap(device, x_gap, y_gap);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_set_gap != nullptr) {
        hook->on_set_gap(device, x_gap, y_gap);
    }
    return error;
}

int32_t display_get_gap_x(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    return api->get_gap_x != nullptr ? api->get_gap_x(device) : 0;
}

int32_t display_get_gap_y(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    return api->get_gap_y != nullptr ? api->get_gap_y(device) : 0;
}

error_t display_invert_color(Device* device, bool invert_color_data) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const error_t error = DISPLAY_DRIVER_API(driver)->invert_color(device, invert_color_data);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_invert_color != nullptr) {
        hook->on_invert_color(device, invert_color_data);
    }
    return error;
}

error_t display_disp_on_off(Device* device, bool on_off) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const error_t error = DISPLAY_DRIVER_API(driver)->disp_on_off(device, on_off);
    const auto* hook = display_hook.load(std::memory_order_acquire);
    if (error == ERROR_NONE && hook != nullptr && hook->on_disp_on_off != nullptr) {
        hook->on_disp_on_off(device, on_off);
    }
    return error;
}

error_t display_disp_sleep(Device* device, bool sleep) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->disp_sleep(device, sleep);
}

enum DisplayColorFormat display_get_color_format(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return DISPLAY_COLOR_FORMAT_MONOCHROME;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->get_color_format(device);
}

uint16_t display_get_resolution_x(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->get_resolution_x(device);
}

uint16_t display_get_resolution_y(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    return DISPLAY_DRIVER_API(driver)->get_resolution_y(device);
}

void display_get_frame_buffer(Device* device, uint8_t index, void** out_buffer) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) {
        *out_buffer = nullptr;
        return;
    }
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->get_frame_buffer == nullptr) {
        *out_buffer = nullptr;
        return;
    }
    api->get_frame_buffer(device, index, out_buffer);
}

uint8_t display_get_frame_buffer_count(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->get_frame_buffer_count == nullptr) {
        return 0;
    }
    return api->get_frame_buffer_count(device);
}

error_t display_get_backlight(Device* device, Device** backlight) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->get_backlight == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    Device* found = nullptr;
    error_t error = api->get_backlight(device, &found);
    if (error != ERROR_NONE) {
        return error;
    }
    error = device_get(found);
    if (error == ERROR_NONE) {
        *backlight = found;
    }
    return error;
}

void display_get_shape(Device* device, DisplayShape* shape) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) {
        *shape = { .shape = DISPLAY_SHAPE_RECTANGLE, .corner_radius = 0 };
        return;
    }
    const auto* driver = device_get_driver(device);
    const auto* api = DISPLAY_DRIVER_API(driver);
    if (api->get_shape == nullptr) {
        *shape = { .shape = DISPLAY_SHAPE_RECTANGLE, .corner_radius = 0 };
        return;
    }
    api->get_shape(device, shape);
}

const struct DeviceType DISPLAY_TYPE {
    .name = "display"
};

}
