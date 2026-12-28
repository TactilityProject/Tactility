// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/buzzer.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#define BUZZER_DRIVER_API(driver) ((struct BuzzerApi*)driver->api)

extern "C" {

error_t buzzer_play(Device* device, const BuzzerNote* notes, size_t count) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    if (notes == nullptr && count != 0) {
        return ERROR_INVALID_ARGUMENT;
    }

    const auto* driver = device_get_driver(device);
    auto* api = BUZZER_DRIVER_API(driver);
    if (api->play == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->play(device, notes, count);
}

error_t buzzer_stop(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    auto* api = BUZZER_DRIVER_API(driver);
    if (api->stop == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->stop(device);
}

bool buzzer_is_playing(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    auto* api = BUZZER_DRIVER_API(driver);
    if (api->is_playing == nullptr) {
        return false;
    }
    return api->is_playing(device);
}

const DeviceType BUZZER_TYPE {
    .name = "buzzer"
};

} // extern "C"
