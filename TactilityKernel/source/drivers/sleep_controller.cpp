// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/sleep_controller.h>
#include <tactility/device.h>
#include <tactility/system_event.h>

#define SLEEP_CONTROLLER_DRIVER_API(driver) ((SleepControllerApi*)driver->api)

extern "C" {

error_t sleep_controller_deep_sleep(Device* device) {
    const PowerEvent event { .action = POWER_ACTION_DEEP_SLEEP, .wake_cause = POWER_WAKE_CAUSE_NONE };
    error_t error = system_event_emit(KERNEL_EVENT_POWER_PREPARE, &event, sizeof(event));
    if (error == ERROR_NONE) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        error = system_event_emit(KERNEL_EVENT_DEEP_SLEEP_PREPARE, nullptr, 0);
#pragma GCC diagnostic pop
    }
    // Drivers that didn't get to prepare must not lose power
    if (error == ERROR_NONE) {
        const auto* driver = device_get_driver(device);
        error = SLEEP_CONTROLLER_DRIVER_API(driver)->deep_sleep(device);
    }
    if (error != ERROR_NONE) {
        system_event_emit(KERNEL_EVENT_POWER_RESUMED, &event, sizeof(event));
    }
    return error;
}

const DeviceType SLEEP_CONTROLLER_TYPE {
    .name = "sleep_controller"
};

}
