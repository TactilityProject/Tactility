#include "devices_common.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>

constexpr auto* TAG = "Tab5";

bool construct_add(Device* device, Device* parent, const char* compatible) {
    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "display_detect: failed to construct %s: %s", device->name, error_to_string(error));
        return false;
    }

    device_set_parent(device, parent);

    Driver* driver = driver_find_compatible(compatible);
    if (driver == nullptr) {
        LOG_E(TAG, "display_detect: no driver registered for %s", compatible);
        device_destruct(device);
        return false;
    }
    device_set_driver(device, driver);

    error = device_add(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "display_detect: failed to add %s: %s", device->name, error_to_string(error));
        device_destruct(device);
        return false;
    }

    return true;
}

bool construct_add_start(Device* device, Device* parent, const char* compatible) {
    Driver* driver = driver_find_compatible(compatible);
    if (driver == nullptr) {
        LOG_E(TAG, "display_detect: no driver registered for %s", compatible);
        return false;
    }

    const error_t error = device_construct_add_start_child(device, parent, driver, nullptr);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "display_detect: failed to start %s: %s", device->name, error_to_string(error));
        return false;
    }

    return true;
}
