// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include <tactility/drivers/gpio.h>

struct ThinknodeM9GpsPowerConfig {
    uint8_t address;
    struct GpioPinSpec pin_enable;
};

#ifdef __cplusplus
}
#endif
