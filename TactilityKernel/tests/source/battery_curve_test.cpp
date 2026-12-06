#include "doctest.h"

#include <tactility/drivers/battery_curve.h>

TEST_CASE("battery_curve_get_capacity clamps to the end points") {
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, 4300), 100);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, 4200), 100);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, 3270), 0);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, 3000), 0);
}

TEST_CASE("battery_curve_get_capacity interpolates between points") {
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LINEAR_1S, 3700), 50);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, 3840), 50);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, 3830), 47);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_2S, 7680), 50);
    CHECK_EQ(battery_curve_get_capacity(BATTERY_CURVE_LIPO_3S, 11520), 50);
}

TEST_CASE("battery_curve_is_valid accepts the reference curves") {
    const BatteryCurve* curves[] = { BATTERY_CURVE_LINEAR_1S, BATTERY_CURVE_LIPO_1S, BATTERY_CURVE_LIPO_2S, BATTERY_CURVE_LIPO_3S, BATTERY_CURVE_LIFEPO4_1S };
    for (const auto* curve : curves) {
        CHECK(battery_curve_is_valid(curve->points, curve->points_length));
    }
}

TEST_CASE("battery_curve_is_valid rejects invalid points") {
    static const uint16_t single_point[] = { 4200, 100 };
    static const uint16_t odd_length[] = { 4200, 100, 3200 };
    static const uint16_t ascending_voltage[] = { 3200, 100, 4200, 0 };
    static const uint16_t equal_voltage[] = { 4200, 100, 4200, 0 };
    static const uint16_t increasing_percentage[] = { 4200, 0, 3200, 100 };
    static const uint16_t percentage_above_100[] = { 4200, 101, 3200, 0 };
    CHECK_FALSE(battery_curve_is_valid(nullptr, 0));
    CHECK_FALSE(battery_curve_is_valid(single_point, 2));
    CHECK_FALSE(battery_curve_is_valid(odd_length, 3));
    CHECK_FALSE(battery_curve_is_valid(ascending_voltage, 4));
    CHECK_FALSE(battery_curve_is_valid(equal_voltage, 4));
    CHECK_FALSE(battery_curve_is_valid(increasing_percentage, 4));
    CHECK_FALSE(battery_curve_is_valid(percentage_above_100, 4));
}
