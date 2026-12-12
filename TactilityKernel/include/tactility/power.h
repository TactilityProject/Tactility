// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A change of the power state of the whole system */
enum PowerAction {
    /** Reboots a device, or starts Tactility again on a computer */
    POWER_ACTION_RESTART,
    /** Turns the system off */
    POWER_ACTION_POWER_OFF,
    /** Sleeps with the RAM kept and resumes where it left off when a wake source is used. The request blocks until then. */
    POWER_ACTION_SUSPEND,
    /** Pauses the CPU until a wake source is used or the wake time passed */
    POWER_ACTION_LIGHT_SLEEP,
    /** Sleeps with the RAM lost: waking up boots the system */
    POWER_ACTION_DEEP_SLEEP,
};

/** @return true when a power controller can perform the action */
bool power_is_supported(enum PowerAction action);

/**
 * Performs a power action with the first power controller that supports it and succeeds.
 * When they all fail, the deprecated mechanisms are tried: power supplies for POWER_OFF, sleep controllers for DEEP_SLEEP
 * without a wake time, and the function of system_restart_set_function() for RESTART.
 * Emits KERNEL_EVENT_POWER_PREPARE synchronously before the action, and KERNEL_EVENT_DEEP_SLEEP_PREPARE too for DEEP_SLEEP.
 * Emits KERNEL_EVENT_POWER_RESUMED when SUSPEND or LIGHT_SLEEP returns, and when the action failed.
 * Emits nothing when the action is not supported.
 * @param[in] action the action
 * @param[in] wake_after_ms the time after which a sleep ends, or 0 to wake only from the wake sources. Ignored by RESTART and POWER_OFF.
 * @retval ERROR_NOT_SUPPORTED nothing can perform the action
 * @retval ERROR_RESOURCE_BUSY another power action is in progress
 * @retval ERROR_OUT_OF_MEMORY the prepare event couldn't be delivered, so the action wasn't performed
 * @retval ERROR_NONE the action was performed (RESTART, POWER_OFF and DEEP_SLEEP typically don't return)
 */
error_t power_request(enum PowerAction action, uint32_t wake_after_ms);

#ifdef __cplusplus
}
#endif
