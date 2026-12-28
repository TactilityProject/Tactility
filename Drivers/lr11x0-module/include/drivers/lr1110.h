// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <tactility/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Field order must match the property order in bindings/semtech,lr1110.yaml */
struct Lr1110Config {
    /** Chip-select index on the parent SPI controller, must match the node's unit address */
    int32_t reg;
    /** SPI clock frequency in kHz */
    uint32_t spi_frequency_khz;
    /** NRESET line (must be an SoC GPIO) */
    struct GpioPinSpec pin_reset;
    /** BUSY line (must be an SoC GPIO) */
    struct GpioPinSpec pin_busy;
    /** Interrupt line, DIO9 of the chip (must be an SoC GPIO) */
    struct GpioPinSpec pin_irq;
    /** Optional module power enable, driven active while the device is started */
    struct GpioPinSpec pin_enable;
    /** Optional antenna switch device */
    struct Device* antenna_switch;
    /** TCXO reference voltage on DIO3 in millivolts, 0 when no TCXO is fitted */
    uint32_t tcxo_millivolts;
    /** Use the LDO regulator instead of the DC-DC converter */
    bool use_regulator_ldo;
    /** DIOs that drive the RF switch: bit 0 DIO5, bit 1 DIO6, bit 2 DIO7, bit 3 DIO8, bit 4 DIO10 */
    uint32_t rf_switch_dios;
    /** RF switch DIO levels in standby */
    uint32_t rf_switch_standby;
    /** RF switch DIO levels while receiving */
    uint32_t rf_switch_rx;
    /** RF switch DIO levels while transmitting with the low power PA */
    uint32_t rf_switch_tx;
    /** RF switch DIO levels while transmitting with the high power PA */
    uint32_t rf_switch_tx_hp;
};

#ifdef __cplusplus
}
#endif
