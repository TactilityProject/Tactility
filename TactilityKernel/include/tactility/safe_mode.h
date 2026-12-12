// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Safe mode lasts one boot, after a crash in the code of an app or kernel module, or after a boot loop.
 * Radios stay off until the user enables them, Wi-Fi provisioning doesn't run, nothing starts automatically
 * and the kernel modules of apps don't load.
 * It is set before the services start.
 */
void safe_mode_set_active(bool active);

/** @return true when the system booted in safe mode */
bool safe_mode_is_active(void);

#ifdef __cplusplus
}
#endif
