// Restarts, powers off and suspends the host in kiosk mode. Otherwise restarting restarts Tactility and powering off exits it.

#include "LinuxDesktop.h"

#include <tactility/driver.h>
#include <tactility/drivers/power_controller.h>

namespace {

bool supports(Device*, PowerAction action) {
    switch (action) {
        case POWER_ACTION_RESTART:
        case POWER_ACTION_POWER_OFF:
            return true;
        case POWER_ACTION_SUSPEND:
            return linux_desktop::getMode() == linux_desktop::Mode::Kiosk;
        default:
            return false;
    }
}

error_t request(Device*, PowerAction action, uint32_t) {
    switch (action) {
        case POWER_ACTION_RESTART:
            linux_desktop::requestReboot();
            return ERROR_NONE;
        case POWER_ACTION_POWER_OFF:
            return linux_desktop::requestPowerOff() ? ERROR_NONE : ERROR_RESOURCE;
        case POWER_ACTION_SUSPEND:
            return linux_desktop::requestSuspend() ? ERROR_NONE : ERROR_RESOURCE;
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

const PowerControllerApi linux_power_api = {
    .supports = supports,
    .request = request,
};

} // namespace

extern "C" {

Driver linux_power_driver = {
    .name = "linux-power",
    .compatible = (const char*[]) { "tactility,linux-power", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &linux_power_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr,
};

}
