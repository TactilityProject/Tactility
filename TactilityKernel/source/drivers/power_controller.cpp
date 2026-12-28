// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/power_controller.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#define POWER_CONTROLLER_DRIVER_API(driver) ((PowerControllerApi*)driver->api)

extern "C" {

bool power_controller_supports(Device* device, PowerAction action) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return POWER_CONTROLLER_DRIVER_API(driver)->supports(device, action);
}

uint32_t power_controller_get_wake_sources(Device* device, PowerAction action) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* api = POWER_CONTROLLER_DRIVER_API(device_get_driver(device));
    if (api->get_wake_sources == nullptr) {
        return POWER_WAKE_SOURCE_TIMER | POWER_WAKE_SOURCE_OTHER;
    }
    return api->get_wake_sources(device, action);
}

PowerWakeCause power_controller_get_wake_cause(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return POWER_WAKE_CAUSE_NONE;
    const auto* api = POWER_CONTROLLER_DRIVER_API(device_get_driver(device));
    return api->get_wake_cause != nullptr ? api->get_wake_cause(device) : POWER_WAKE_CAUSE_NONE;
}

error_t power_controller_request(Device* device, PowerAction action, uint32_t wake_after_ms) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return POWER_CONTROLLER_DRIVER_API(driver)->request(device, action, wake_after_ms);
}

const DeviceType POWER_CONTROLLER_TYPE {
    .name = "power_controller"
};

}
