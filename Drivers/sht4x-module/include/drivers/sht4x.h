// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <tactility/error.h>

struct Device;

#ifdef __cplusplus
extern "C" {
#endif

struct Sht4xConfig {
    /** Address on bus */
    uint8_t address;
};

/**
 * Measure the temperature and the relative humidity.
 * The output pointers must not be null.
 * @param[in]  device             sht4x device
 * @param[out] celsius            temperature in degrees Celsius
 * @param[out] humidity_percent   relative humidity in percent, clamped to [0, 100]
 * @return ERROR_NONE on success, ERROR_INVALID_STATE when the data failed its checksum
 */
error_t sht4x_read(struct Device* device, float* celsius, float* humidity_percent);

#ifdef __cplusplus
}
#endif
