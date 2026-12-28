// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <tactility/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Field order must match the property order in bindings/st,st25r3916.yaml */
struct St25r3916Config {
    /** Chip-select index on the parent SPI controller, must match the node's unit address */
    int32_t reg;
    /** SPI clock frequency in kHz */
    uint32_t spi_frequency_khz;
    /** Interrupt line, active high */
    struct GpioPinSpec pin_irq;
    /** Optional pin that switches the power of the reader */
    struct GpioPinSpec pin_enable;
};

/** The configuration of a reader on an I2C bus. The driver polls its interrupts. */
struct St25r3916I2cConfig {
    /** I2C address, must match the node's unit address */
    int32_t reg;
};

#ifdef __cplusplus
}
#endif
