// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Sets the clock of the system.
 * @param[in] unix_time_ms milliseconds since the Unix epoch
 * @retval ERROR_NONE the clock was set
 */
typedef error_t (*SystemTimeSetFunction)(int64_t unix_time_ms);

/**
 * Sets how the clock of the system is set. Platforms that own their clock call it when they start.
 * @param[in] function the function, or NULL when the clock is managed elsewhere (e.g. by the operating system of a computer)
 */
void system_time_set_function(SystemTimeSetFunction function);

/**
 * Sets the clock of the system from a trusted time source (e.g. NTP, GPS or a paired phone)
 * and emits KERNEL_EVENT_TIME_CHANGED, so listeners such as the RTC are updated.
 * @param[in] unix_time_ms milliseconds since the Unix epoch
 * @retval ERROR_NONE the clock was set
 * @retval ERROR_NOT_SUPPORTED the clock is managed elsewhere
 * @return any other error of the function that was set with system_time_set_function(), when it failed to set the clock
 */
error_t system_time_set(int64_t unix_time_ms);

/**
 * @return true when the clock is known to be correct: it was set with system_time_set(),
 * or it is managed elsewhere (no function was set with system_time_set_function())
 */
bool system_time_is_synced(void);

#ifdef __cplusplus
}
#endif
