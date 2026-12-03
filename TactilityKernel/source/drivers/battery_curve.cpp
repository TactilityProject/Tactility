// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/battery_curve.h>

static constexpr uint16_t LINEAR_1S_POINTS[] = { BATTERY_CURVE_LINEAR_POINTS(1) };
static constexpr uint16_t LIPO_1S_POINTS[] = { BATTERY_CURVE_LIPO_POINTS(1) };
static constexpr uint16_t LIPO_2S_POINTS[] = { BATTERY_CURVE_LIPO_POINTS(2) };
static constexpr uint16_t LIPO_3S_POINTS[] = { BATTERY_CURVE_LIPO_POINTS(3) };
static constexpr uint16_t LIFEPO4_1S_POINTS[] = { BATTERY_CURVE_LIFEPO4_POINTS(1) };

#define CURVE(points) { points, sizeof(points) / sizeof(points[0]) }

extern "C" {

const BatteryCurve battery_curve_linear_1s = CURVE(LINEAR_1S_POINTS);
const BatteryCurve battery_curve_lipo_1s = CURVE(LIPO_1S_POINTS);
const BatteryCurve battery_curve_lipo_2s = CURVE(LIPO_2S_POINTS);
const BatteryCurve battery_curve_lipo_3s = CURVE(LIPO_3S_POINTS);
const BatteryCurve battery_curve_lifepo4_1s = CURVE(LIFEPO4_1S_POINTS);

bool battery_curve_is_valid(const uint16_t* points, uint32_t points_length) {
    if (points == nullptr || points_length < 4 || points_length % 2 != 0) {
        return false;
    }

    for (uint32_t i = 0; i < points_length; i += 2) {
        if (points[i + 1] > 100) {
            return false;
        }
        if (i > 0 && (points[i] >= points[i - 2] || points[i + 1] > points[i - 1])) {
            return false;
        }
    }

    return true;
}

int battery_curve_get_capacity(const BatteryCurve* curve, int millivolt) {
    const uint16_t* points = curve->points;
    if (millivolt >= points[0]) {
        return points[1];
    }

    for (uint32_t i = 2; i < curve->points_length; i += 2) {
        const int low_mv = points[i];
        if (millivolt >= low_mv) {
            const int high_mv = points[i - 2];
            const int high_percentage = points[i - 1];
            const int low_percentage = points[i + 1];
            return low_percentage + (millivolt - low_mv) * (high_percentage - low_percentage) / (high_mv - low_mv);
        }
    }

    return points[curve->points_length - 1];
}

}
