// Restarts, powers off and suspends the host in kiosk mode. Otherwise restarting restarts Tactility and powering off exits it.

#include "LinuxDesktop.h"

#include <tactility/driver.h>
#include <tactility/drivers/power_controller.h>

namespace {

/** Read when the device starts, as supports() can run on the LVGL thread */
bool suspend_supported = false;

error_t start(Device*) {
    suspend_supported = linux_desktop::getMode() == linux_desktop::Mode::Kiosk && linux_desktop::canSuspend();
    return ERROR_NONE;
}

bool supports(Device*, PowerAction action) {
    switch (action) {
        case POWER_ACTION_RESTART:
        case POWER_ACTION_POWER_OFF:
            return true;
        case POWER_ACTION_SUSPEND:
            return suspend_supported;
        default:
            return false;
    }
}

error_t request(Device*, PowerAction action, uint32_t wake_after_ms) {
    switch (action) {
        case POWER_ACTION_RESTART:
            linux_desktop::requestReboot();
            return ERROR_NONE;
        case POWER_ACTION_POWER_OFF:
            return linux_desktop::requestPowerOff() ? ERROR_NONE : ERROR_RESOURCE;
        case POWER_ACTION_SUSPEND:
            // The host wakes only on its own wake sources
            if (wake_after_ms != 0) {
                return ERROR_NOT_SUPPORTED;
            }
            return linux_desktop::requestSuspend() ? ERROR_NONE : ERROR_RESOURCE;
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

/** The host wakes only on its own wake sources */
uint32_t get_wake_sources(Device*, PowerAction) {
    return POWER_WAKE_SOURCE_OTHER;
}

const PowerControllerApi linux_power_api = {
    .supports = supports,
    .request = request,
    .get_wake_sources = get_wake_sources,
    .get_wake_cause = nullptr,
};

} // namespace

extern "C" {

Driver linux_power_driver = {
    .name = "linux-power",
    .compatible = (const char*[]) { "tactility,linux-power", nullptr },
    .start_device = start,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &linux_power_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr,
};

}
