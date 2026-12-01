// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <tactility/drivers/linux_gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(linux_gpio, struct LinuxGpioConfig)

#ifdef __cplusplus
}
#endif
