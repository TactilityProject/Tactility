// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/touch.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#define TOUCH_DRIVER_API(driver) ((struct TouchApi*)driver->api)

extern "C" {

error_t touch_enter_sleep(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const auto* api = TOUCH_DRIVER_API(driver);
    if (api->enter_sleep == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->enter_sleep(device);
}

error_t touch_exit_sleep(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const auto* api = TOUCH_DRIVER_API(driver);
    if (api->exit_sleep == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->exit_sleep(device);
}

error_t touch_read_data(Device* device, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->read_data(device, timeout);
}

bool touch_get_touched_points(Device* device, uint16_t* x, uint16_t* y, uint16_t* strength, uint8_t* point_count, uint8_t max_point_count) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->get_touched_points(device, x, y, strength, point_count, max_point_count);
}

error_t touch_set_swap_xy(Device* device, bool swap) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->set_swap_xy(device, swap);
}

error_t touch_get_swap_xy(Device* device, bool* swap) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->get_swap_xy(device, swap);
}

error_t touch_set_mirror_x(Device* device, bool mirror) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->set_mirror_x(device, mirror);
}

error_t touch_get_mirror_x(Device* device, bool* mirror) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->get_mirror_x(device, mirror);
}

error_t touch_set_mirror_y(Device* device, bool mirror) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->set_mirror_y(device, mirror);
}

error_t touch_get_mirror_y(Device* device, bool* mirror) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return TOUCH_DRIVER_API(driver)->get_mirror_y(device, mirror);
}

const struct DeviceType TOUCH_TYPE {
    .name = "touch"
};

}
