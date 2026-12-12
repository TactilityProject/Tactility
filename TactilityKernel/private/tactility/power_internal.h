// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/power.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Restarts the system when no power controller supports POWER_ACTION_RESTART. Set by system_restart_set_function(). */
void power_set_fallback_restart_function(void (*function)(void));

/** @return true when the fallback restart function is set */
bool power_has_fallback_restart_function(void);

#ifdef __cplusplus
}
#endif
