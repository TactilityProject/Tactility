// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Whether the HID device is stopped to bind another driver, so a stop that fails leaves it with its driver */
bool hid_is_replacing_driver(const struct Device* device);

#ifdef __cplusplus
}
#endif
