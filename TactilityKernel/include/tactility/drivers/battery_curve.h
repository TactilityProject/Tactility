// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Battery discharge curve, used to estimate the charge level from the battery voltage.
 *
 * The points are flattened (millivolt, percentage) pairs, ordered by strictly descending voltage,
 * with a percentage in [0, 100] that doesn't increase. Voltages between points are interpolated
 * linearly. Voltages outside the curve map to the percentage of the nearest end point.
 *
 * A "simple-battery" devicetree node selects one with `ocv-capacity-curve` or `ocv-capacity-points` (see battery.h).
 */
struct BatteryCurve {
    const uint16_t* points;
    /** Number of values in points (2 per point) */
    uint32_t points_length;
};

// Reference curves, as flattened (millivolt, percentage) pairs. The cell based ones are multiplied by the number of cells in series.
// WARNING: these are generic approximations. Use the discharge curve from the datasheet of the battery
// (with ocv-capacity-points) when it is available.

/** Linear 3200-4200 mV per cell */
#define BATTERY_CURVE_LINEAR_POINTS(cells) \
    4200 * (cells), 100, \
    3200 * (cells), 0

/** LiPo/Li-ion at rest, 4.2V per cell */
#define BATTERY_CURVE_LIPO_POINTS(cells) \
    4200 * (cells), 100, \
    4150 * (cells), 95, \
    4110 * (cells), 90, \
    4080 * (cells), 85, \
    4020 * (cells), 80, \
    3980 * (cells), 75, \
    3950 * (cells), 70, \
    3910 * (cells), 65, \
    3870 * (cells), 60, \
    3850 * (cells), 55, \
    3840 * (cells), 50, \
    3820 * (cells), 45, \
    3800 * (cells), 40, \
    3790 * (cells), 35, \
    3770 * (cells), 30, \
    3750 * (cells), 25, \
    3730 * (cells), 20, \
    3710 * (cells), 15, \
    3690 * (cells), 10, \
    3610 * (cells), 5, \
    3270 * (cells), 0

/** LiFePO4 at rest, 3.4V per cell */
#define BATTERY_CURVE_LIFEPO4_POINTS(cells) \
    3400 * (cells), 100, \
    3350 * (cells), 99, \
    3320 * (cells), 90, \
    3300 * (cells), 70, \
    3270 * (cells), 40, \
    3260 * (cells), 30, \
    3250 * (cells), 20, \
    3220 * (cells), 17, \
    3200 * (cells), 14, \
    3000 * (cells), 9, \
    2500 * (cells), 0

extern const struct BatteryCurve battery_curve_linear_1s;
extern const struct BatteryCurve battery_curve_lipo_1s;
extern const struct BatteryCurve battery_curve_lipo_2s;
extern const struct BatteryCurve battery_curve_lipo_3s;
extern const struct BatteryCurve battery_curve_lifepo4_1s;

#define BATTERY_CURVE_LINEAR_1S (&battery_curve_linear_1s)
#define BATTERY_CURVE_LIPO_1S (&battery_curve_lipo_1s)
#define BATTERY_CURVE_LIPO_2S (&battery_curve_lipo_2s)
#define BATTERY_CURVE_LIPO_3S (&battery_curve_lipo_3s)
#define BATTERY_CURVE_LIFEPO4_1S (&battery_curve_lifepo4_1s)

/**
 * @brief Checks whether the points meet the requirements of a BatteryCurve.
 * @param[in] points the flattened (millivolt, percentage) pairs
 * @param[in] points_length the number of values in points
 * @return true when there are at least 2 points, the voltage strictly descends and the percentage is in [0, 100] and doesn't increase
 */
bool battery_curve_is_valid(const uint16_t* points, uint32_t points_length);

/**
 * @brief Estimates the charge level of a battery.
 * @param[in] curve the discharge curve, which must be valid (see battery_curve_is_valid())
 * @param[in] millivolt the battery voltage
 * @return the charge level in [0, 100]
 */
int battery_curve_get_capacity(const struct BatteryCurve* curve, int millivolt);

#ifdef __cplusplus
}
#endif
