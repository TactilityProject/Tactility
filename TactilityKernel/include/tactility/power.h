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

/** Flags for what can end a sleep */
enum PowerWakeSource {
    /** A wake time: wake_after_ms of power_request() */
    POWER_WAKE_SOURCE_TIMER = 1 << 0,
    /** Wake pins, e.g. a button */
    POWER_WAKE_SOURCE_PIN = 1 << 1,
    /** Another wake source, e.g. one of the host */
    POWER_WAKE_SOURCE_OTHER = 1 << 2,
};

/** What ended the last SUSPEND, LIGHT_SLEEP or DEEP_SLEEP */
enum PowerWakeCause {
    /** The system didn't wake from a sleep: it started after a power on or reset, or hasn't slept since */
    POWER_WAKE_CAUSE_NONE,
    /** The wake time passed */
    POWER_WAKE_CAUSE_TIMER,
    /** A wake pin became active */
    POWER_WAKE_CAUSE_PIN,
    /** A wake source that has no cause of its own */
    POWER_WAKE_CAUSE_OTHER,
};

/** @return true when a power controller can perform the action without a wake time */
bool power_is_supported(enum PowerAction action);

/** @return true when a power controller can perform the action with a wake time, so a sleep ends after a time */
bool power_is_supported_with_wake_time(enum PowerAction action);

/**
 * Performs a power action with the first power controller that supports it and succeeds.
 * For a sleep, only controllers with a timer are used when wake_after_ms isn't 0, and only controllers with another wake source when it is 0.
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

/**
 * After a DEEP_SLEEP this is the cause of the wakeup that booted the system.
 * After a SUSPEND or LIGHT_SLEEP it is valid once power_request() returned.
 * @return the cause of the last wakeup from a sleep, from the first power controller that reports one
 */
enum PowerWakeCause power_get_wake_cause(void);

#ifdef __cplusplus
}
#endif
