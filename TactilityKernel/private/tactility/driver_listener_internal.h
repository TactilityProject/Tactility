// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/driver_listener.h>

#ifdef __cplusplus
extern "C" {
#endif

void driver_listener_notify(struct Driver* driver, enum DriverEvent event);

#ifdef __cplusplus
}
#endif
