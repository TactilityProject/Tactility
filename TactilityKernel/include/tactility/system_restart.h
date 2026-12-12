// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Restarts the system: it reboots a device, and starts Tactility again on a computer.
 * It is called on the thread that requested the restart. It may return when the restart happens later, e.g. after an orderly exit.
 */
typedef void (*SystemRestartFunction)(void);

/**
 * Sets how the system restarts when no power controller supports POWER_ACTION_RESTART.
 * @deprecated Add a POWER_CONTROLLER_TYPE device that supports POWER_ACTION_RESTART
 * @param[in] function the function, or NULL when the system can't restart
 */
__attribute__((deprecated("Add a POWER_CONTROLLER_TYPE device that supports POWER_ACTION_RESTART")))
void system_restart_set_function(SystemRestartFunction function);

/**
 * @deprecated Use power_is_supported(POWER_ACTION_RESTART)
 * @return true when the system can restart
 */
__attribute__((deprecated("Use power_is_supported(POWER_ACTION_RESTART)")))
bool system_restart_is_supported(void);

/**
 * Restarts the system.
 * @deprecated Use power_request(POWER_ACTION_RESTART, 0)
 * @retval ERROR_NOT_SUPPORTED the system can't restart
 */
__attribute__((deprecated("Use power_request(POWER_ACTION_RESTART, 0)")))
error_t system_restart(void);

#ifdef __cplusplus
}
#endif
