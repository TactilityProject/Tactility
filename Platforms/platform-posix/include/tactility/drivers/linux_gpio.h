// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/gpio_controller.h>

#ifdef __cplusplus
extern "C" {
#endif

struct LinuxGpioConfig {
    uint8_t gpioCount;
    const char* path;
};

#ifdef __cplusplus
}
#endif
