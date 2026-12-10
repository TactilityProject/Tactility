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
 * Sets how the system restarts. Platforms and devices that can restart call it when they start.
 * @param[in] function the function, or NULL when the system can't restart
 */
void system_restart_set_function(SystemRestartFunction function);

/** @return true when the system can restart */
bool system_restart_is_supported(void);

/**
 * Restarts the system.
 * @retval ERROR_NOT_SUPPORTED the system can't restart
 */
error_t system_restart(void);

#ifdef __cplusplus
}
#endif
