#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/adc_controller.h>
#include <tactility/drivers/battery_sense.h>
#include <tactility/drivers/power_supply.h>

static int mock_raw = 0;

static error_t mock_read_raw(Device*, uint8_t, int* out_raw, TickType_t) {
    *out_raw = mock_raw;
    return ERROR_NONE;
}

static const AdcControllerApi mock_adc_api = { .read_raw = mock_read_raw };

static Driver mock_adc_driver = {
    .name = "battery_sense_test_adc",
    .compatible = (const char*[]) { "battery-sense-test-adc", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &mock_adc_api,
    .device_type = &ADC_CONTROLLER_TYPE,
    .internal = nullptr
};

static int read_voltage(Device* battery_sense) {
    int voltage = -1;
    device_for_each_child(battery_sense, &voltage, [](Device* child, void* context) {
        PowerSupplyPropertyValue value = {};
        CHECK_EQ(power_supply_get_property(child, POWER_SUPPLY_PROP_VOLTAGE, &value), ERROR_NONE);
        *static_cast<int*>(context) = value.int_value;
        return false;
    });
    return voltage;
}

static void check_voltage(uint32_t raw_offset, int raw, int expected_mv) {
    BatterySenseConfig config = {
        .io_channel = { nullptr, 0 },
        .reference_voltage_mv = 4095,
        .multiplier = 2000,
        .monitored_battery = nullptr,
        .raw_offset = raw_offset,
    };
    Device adc { .name = "battery_sense_test_adc", .config = nullptr, .parent = nullptr };
    Device battery_sense { .name = "battery_sense_test", .config = &config, .parent = nullptr };
    config.io_channel.adc_controller = &adc;

    REQUIRE_EQ(driver_construct_add(&mock_adc_driver), ERROR_NONE);
    REQUIRE_EQ(device_construct_add_start(&adc, "battery-sense-test-adc"), ERROR_NONE);
    REQUIRE_EQ(device_construct_add_start(&battery_sense, "battery-sense"), ERROR_NONE);

    mock_raw = raw;
    CHECK_EQ(read_voltage(&battery_sense), expected_mv);

    CHECK_EQ(device_stop(&battery_sense), ERROR_NONE);
    CHECK_EQ(device_remove(&battery_sense), ERROR_NONE);
    CHECK_EQ(device_destruct(&battery_sense), ERROR_NONE);
    CHECK_EQ(device_stop(&adc), ERROR_NONE);
    CHECK_EQ(device_remove(&adc), ERROR_NONE);
    CHECK_EQ(device_destruct(&adc), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&mock_adc_driver), ERROR_NONE);
}

TEST_CASE("battery-sense converts the raw value with the reference voltage and multiplier") {
    check_voltage(0, 1900, 3800);
}

TEST_CASE("battery-sense subtracts the raw offset") {
    check_voltage(2000, 3900, 3800);
    check_voltage(2000, 2000, 0);
}
