// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <tactility/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Field order must match the property order in bindings/nxp,pn532.yaml */
struct Pn532Config {
    /** I2C address, 0x24 for all PN532 chips */
    uint8_t address;
    /** Low when the PN532 has a frame to read */
    struct GpioPinSpec pin_irq;
    /** Optional RSTPDN line, active low */
    struct GpioPinSpec pin_reset;
};

#ifdef __cplusplus
}
#endif
