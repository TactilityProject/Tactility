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

    /**
     * @brief Checks whether a sleep can only end on a timer, because the controller has no other wake source.
     * Optional: NULL means that every supported action works without a wake time.
     * @param[in] device the power controller device
     * @param[in] action a supported action
     * @return true when the action needs a wake_after_ms other than 0
     */
    bool (*requires_wake_time)(struct Device* device, enum PowerAction action);

    /**
     * @brief Gets the cause of the last wakeup from a sleep of this controller.
     * Optional: NULL means POWER_WAKE_CAUSE_NONE.
     * @param[in] device the power controller device
     * @return the cause, or POWER_WAKE_CAUSE_NONE when the system didn't wake from a sleep of this controller
     */
    enum PowerWakeCause (*get_wake_cause)(struct Device* device);
};

/**
 * @brief Checks whether the specified power controller can perform an action.
 */
bool power_controller_supports(struct Device* device, enum PowerAction action);

/**
 * @brief Checks whether the specified power controller can only perform a supported action with a wake time.
 */
bool power_controller_requires_wake_time(struct Device* device, enum PowerAction action);

/**
 * @brief Gets the cause of the last wakeup from a sleep of the specified power controller.
 */
enum PowerWakeCause power_controller_get_wake_cause(struct Device* device);

/**
 * @brief Performs an action with the specified power controller, without emitting system events.
 */
error_t power_controller_request(struct Device* device, enum PowerAction action, uint32_t wake_after_ms);

extern const struct DeviceType POWER_CONTROLLER_TYPE;

#ifdef __cplusplus
}
#endif
