// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#include <tactility/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Ov3660Config {
    /** I2C address (0x3C) */
    uint8_t address;
    /** Counterclockwise rotation in degrees that puts the picture upright */
    uint16_t rotation_offset;
    struct GpioPinSpec pin_d0;
    struct GpioPinSpec pin_d1;
    struct GpioPinSpec pin_d2;
    struct GpioPinSpec pin_d3;
    struct GpioPinSpec pin_d4;
    struct GpioPinSpec pin_d5;
    struct GpioPinSpec pin_d6;
    struct GpioPinSpec pin_d7;
    struct GpioPinSpec pin_vsync;
    struct GpioPinSpec pin_de;
    struct GpioPinSpec pin_pclk;
    struct GpioPinSpec pin_xclk;
};

#ifdef __cplusplus
}
#endif
