// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/adc.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct BatterySenseConfig {
    /** The ADC channel connected to the battery sense circuit */
    struct AdcChannelSpec io_channel;
    /** The ADC's effective full-scale reference voltage at the channel's configured attenuation, in mV */
    uint32_t reference_voltage_mv;
    /** Voltage divider correction factor, fixed-point with 3 decimals (1000 = 1.000, i.e. no division) */
    uint32_t multiplier;
    /** The "simple-battery" device used to derive POWER_SUPPLY_PROP_CAPACITY, NULL for a 1S LiPo */
    struct Device* monitored_battery;
    /** The raw ADC value at 0 V */
    uint32_t raw_offset;
};

#ifdef __cplusplus
}
#endif
