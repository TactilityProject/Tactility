// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/buzzer.h>
#include <tactility/device.h>

#define BUZZER_DRIVER_API(driver) ((struct BuzzerApi*)driver->api)

extern "C" {

error_t buzzer_play(Device* device, const BuzzerNote* notes, size_t count) {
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

const DeviceType BUZZER_TYPE {
    .name = "buzzer"
};

} // extern "C"
