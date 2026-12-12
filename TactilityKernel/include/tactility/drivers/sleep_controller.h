// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <tactility/device.h>
#include <tactility/error.h>

/**
 * @brief API for sleep controller drivers.
 * @deprecated Implement PowerControllerApi with POWER_ACTION_DEEP_SLEEP. power_request() still uses sleep controllers when no power controller supports deep sleep.
 */
struct SleepControllerApi {
    /**
     * @brief Puts the system into deep sleep, configured with the driver's wakeup sources.
     * @param[in] device the sleep controller device
     * @retval ERROR_NOT_SUPPORTED when the configured wakeup sources are not supported
     * @retval ERROR_NONE when the operation was successful (this call typically does not return)
     */
    error_t (*deep_sleep)(struct Device* device);
};

/**
 * @brief Puts the system into deep sleep using the specified sleep controller device.
 * Emits KERNEL_EVENT_POWER_PREPARE and KERNEL_EVENT_DEEP_SLEEP_PREPARE synchronously before entering deep sleep.
 * @deprecated Use power_request(POWER_ACTION_DEEP_SLEEP, 0)
 */
__attribute__((deprecated("Use power_request(POWER_ACTION_DEEP_SLEEP, 0)")))
error_t sleep_controller_deep_sleep(struct Device* device);

/** @deprecated Use POWER_CONTROLLER_TYPE */
extern const struct DeviceType SLEEP_CONTROLLER_TYPE;

#ifdef __cplusplus
}
#endif
