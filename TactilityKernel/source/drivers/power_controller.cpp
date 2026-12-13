// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/power_controller.h>
#include <tactility/device.h>

#define POWER_CONTROLLER_DRIVER_API(driver) ((PowerControllerApi*)driver->api)

extern "C" {

bool power_controller_supports(Device* device, PowerAction action) {
    const auto* driver = device_get_driver(device);
    return POWER_CONTROLLER_DRIVER_API(driver)->supports(device, action);
}

bool power_controller_requires_wake_time(Device* device, PowerAction action) {
    const auto* api = POWER_CONTROLLER_DRIVER_API(device_get_driver(device));
    return api->requires_wake_time != nullptr && api->requires_wake_time(device, action);
}

PowerWakeCause power_controller_get_wake_cause(Device* device) {
    const auto* api = POWER_CONTROLLER_DRIVER_API(device_get_driver(device));
    return api->get_wake_cause != nullptr ? api->get_wake_cause(device) : POWER_WAKE_CAUSE_NONE;
}

error_t power_controller_request(Device* device, PowerAction action, uint32_t wake_after_ms) {
    const auto* driver = device_get_driver(device);
    return POWER_CONTROLLER_DRIVER_API(driver)->request(device, action, wake_after_ms);
}

const DeviceType POWER_CONTROLLER_TYPE {
    .name = "power_controller"
};

}
