// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/battery_curve.h>
#include <tactility/error.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

/**
 * @brief Describes the battery of a device ("simple-battery" in the devicetree).
 *
 * Drivers that estimate the charge level from the battery voltage refer to it with
 * `monitored-battery = <&battery>;`.
 */
struct BatteryConfig {
    /** Reference discharge curve, open-circuit voltage to capacity */
    const struct BatteryCurve* ocv_capacity_curve;
    /** Custom discharge curve as flattened (millivolt, percentage) pairs, overrides ocv_capacity_curve when set */
    const uint16_t* ocv_capacity_points;
    uint32_t ocv_capacity_points_length;
};

/**
 * @brief Estimates the charge level of a battery from its voltage.
 * @param[in] battery the "simple-battery" device, or NULL to use BATTERY_CURVE_LIPO_1S
 * @param[in] millivolt the battery voltage
 * @param[out] out_capacity the charge level in [0, 100]
 * @retval ERROR_INVALID_STATE when the battery device is not ready (e.g. its curve is invalid)
 * @retval ERROR_NONE when the operation was successful
 */
error_t battery_get_capacity(struct Device* battery, int millivolt, int* out_capacity);

#ifdef __cplusplus
}
#endif
