// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <gps/gps.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

/**
 * @brief Forgets that the receiver of a "tactility,gps-generic" device is configured.
 * The next start checks and configures the receiver again. Call it when the receiver lost its configuration,
 * e.g. when its power was switched off.
 * @param[in] device the GPS device
 */
void gps_uart_mark_unconfigured(struct Device* device);

#ifdef __cplusplus
}
#endif
