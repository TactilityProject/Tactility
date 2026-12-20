// SPDX-License-Identifier: Apache-2.0
#include <tactility/system_restart.h>

#include <tactility/power.h>
#include <tactility/power_internal.h>

extern "C" {

void system_restart_set_function(SystemRestartFunction function) {
    power_set_fallback_restart_function(function);
}

bool system_restart_is_supported(void) {
    return power_is_supported(POWER_ACTION_RESTART);
}

error_t system_restart(void) {
    return power_request(POWER_ACTION_RESTART, 0);
}

}
