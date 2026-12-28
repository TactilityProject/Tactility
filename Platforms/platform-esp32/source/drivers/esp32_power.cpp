// SPDX-License-Identifier: Apache-2.0
#include <esp_system.h>

#include <tactility/driver.h>
#include <tactility/drivers/power_controller.h>

extern "C" {

static bool supports(Device*, PowerAction action) {
    return action == POWER_ACTION_RESTART;
}

static error_t request(Device*, PowerAction action, uint32_t) {
    if (action != POWER_ACTION_RESTART) {
        return ERROR_NOT_SUPPORTED;
    }
    esp_restart();
    return ERROR_NONE;
}

static const PowerControllerApi esp32_power_api = {
    .supports = supports,
    .request = request,
    .get_wake_sources = nullptr,
    .get_wake_cause = nullptr,
};

Driver esp32_power_driver = {
    .name = "esp32_power",
    .compatible = (const char*[]) { "espressif,esp32-power", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &esp32_power_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr
};

} // extern "C"
