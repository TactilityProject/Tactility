// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <tactility/device.h>
#include <tactility/error.h>
#include <tactility/power.h>

/**
 * @brief API for drivers that can restart, power off or put the system to sleep.
 * Use power_request() to perform an action: it emits the system events and picks the controller.
 * power_request() holds a reference to the device but no lock while it calls these functions.
 */
struct PowerControllerApi {
    /**
     * @brief Checks whether the controller can perform an action.
     * @param[in] device the power controller device
     * @param[in] action the action
     * @return true when the action is supported
     */
    bool (*supports)(struct Device* device, enum PowerAction action);

    /**
     * @brief Performs an action.
     * @param[in] device the power controller device
     * @param[in] action the action
     * @param[in] wake_after_ms the time after which a sleep ends, or 0 to wake only from the wake sources
     * @retval ERROR_NOT_SUPPORTED when the action is not supported
     * @retval ERROR_NONE when the action was performed
     */
    error_t (*request)(struct Device* device, enum PowerAction action, uint32_t wake_after_ms);
};

/**
 * @brief Checks whether the specified power controller can perform an action.
 */
bool power_controller_supports(struct Device* device, enum PowerAction action);

/**
 * @brief Performs an action with the specified power controller, without emitting system events.
 */
error_t power_controller_request(struct Device* device, enum PowerAction action, uint32_t wake_after_ms);

extern const struct DeviceType POWER_CONTROLLER_TYPE;

#ifdef __cplusplus
}
#endif
