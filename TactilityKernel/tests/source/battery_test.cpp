#include "doctest.h"

#include <tactility/device.h>
#include <tactility/drivers/battery.h>

#include <initializer_list>

TEST_CASE("battery_get_capacity without a battery uses a 1S LiPo") {
    int capacity = -1;
    CHECK_EQ(battery_get_capacity(nullptr, 3840, &capacity), ERROR_NONE);
    CHECK_EQ(capacity, 50);
}

TEST_CASE("battery_get_capacity uses the reference curve") {
    BatteryConfig config = { BATTERY_CURVE_LIPO_2S, nullptr, 0 };
    Device device { .name = "battery_test_reference", .config = &config, .parent = nullptr };
    REQUIRE_EQ(device_construct_add(&device, "simple-battery"), ERROR_NONE);
    REQUIRE_EQ(device_start(&device), ERROR_NONE);

    int capacity = -1;
    CHECK_EQ(battery_get_capacity(&device, 7680, &capacity), ERROR_NONE);
    CHECK_EQ(capacity, 50);

    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
}

TEST_CASE("battery_get_capacity prefers custom points") {
    static const uint16_t points[] = { 4000, 100, 3000, 0 };
    BatteryConfig config = { BATTERY_CURVE_LIPO_1S, points, 4 };
    Device device { .name = "battery_test_points", .config = &config, .parent = nullptr };
    REQUIRE_EQ(device_construct_add(&device, "simple-battery"), ERROR_NONE);
    REQUIRE_EQ(device_start(&device), ERROR_NONE);

    int capacity = -1;
    CHECK_EQ(battery_get_capacity(&device, 3500, &capacity), ERROR_NONE);
    CHECK_EQ(capacity, 50);

    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
}

TEST_CASE("battery with invalid points doesn't start") {
    static const uint16_t points[] = { 3000, 100, 4000, 0 };
    BatteryConfig config = { BATTERY_CURVE_LIPO_1S, points, 4 };
    Device device { .name = "battery_test_invalid", .config = &config, .parent = nullptr };
    REQUIRE_EQ(device_construct_add(&device, "simple-battery"), ERROR_NONE);
    CHECK_NE(device_start(&device), ERROR_NONE);

    int capacity = -1;
    CHECK_EQ(battery_get_capacity(&device, 3500, &capacity), ERROR_INVALID_STATE);

    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
}

TEST_CASE("battery without points and a missing or invalid curve doesn't start") {
    static const uint16_t invalid_points[] = { 3000, 100, 4000, 0 };
    static const BatteryCurve invalid_curve = { invalid_points, 4 };
    for (const BatteryCurve* curve : { static_cast<const BatteryCurve*>(nullptr), &invalid_curve }) {
        BatteryConfig config = { curve, nullptr, 0 };
        Device device { .name = "battery_test_invalid_curve", .config = &config, .parent = nullptr };
        REQUIRE_EQ(device_construct_add(&device, "simple-battery"), ERROR_NONE);
        CHECK_NE(device_start(&device), ERROR_NONE);

        int capacity = -1;
        CHECK_EQ(battery_get_capacity(&device, 3500, &capacity), ERROR_INVALID_STATE);

        CHECK_EQ(device_remove(&device), ERROR_NONE);
        CHECK_EQ(device_destruct(&device), ERROR_NONE);
    }
}
