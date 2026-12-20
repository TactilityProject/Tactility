// SPDX-License-Identifier: Apache-2.0
#include <drivers/elecrow_stc8.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/power_supply.h>

#define GET_CONFIG(device) (static_cast<const ElecrowStc8Config*>((device)->config))

static const TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(50);

// Every register must be read in its own transaction
static constexpr uint8_t REG_BATTERY_MILLIVOLT_LOW = 0x04;
static constexpr uint8_t REG_BATTERY_MILLIVOLT_HIGH = 0x05;
static constexpr uint8_t REG_BATTERY_PERCENTAGE = 0x08;
static constexpr uint8_t REG_CHARGE_STATE = 0x09;

static constexpr uint8_t CHARGE_STATE_CHARGING = 1;

// Without a battery, the chip measures about 4500 mV from the charger and reports 100%
static constexpr int MAX_BATTERY_MILLIVOLT = 4350;

extern "C" {

static error_t read_register(Device* device, uint8_t reg, uint8_t* out_value) {
    const auto error = i2c_controller_register8_get(device_get_parent(device), GET_CONFIG(device)->address, reg, out_value, I2C_TIMEOUT);
    return error == ERROR_NONE ? ERROR_NONE : ERROR_NOT_FOUND;
}

/** @retval ERROR_NOT_FOUND when reading failed or no battery is connected */
static error_t read_battery_millivolt(Device* device, int* out_millivolt) {
    uint8_t low = 0;
    uint8_t high = 0;
    if (read_register(device, REG_BATTERY_MILLIVOLT_LOW, &low) != ERROR_NONE ||
        read_register(device, REG_BATTERY_MILLIVOLT_HIGH, &high) != ERROR_NONE) {
        return ERROR_NOT_FOUND;
    }
    *out_millivolt = (high << 8) | low;
    return *out_millivolt <= MAX_BATTERY_MILLIVOLT ? ERROR_NONE : ERROR_NOT_FOUND;
}

static bool supports_property(Device*, PowerSupplyProperty property) {
    switch (property) {
        case POWER_SUPPLY_PROP_VOLTAGE:
        case POWER_SUPPLY_PROP_CAPACITY:
        case POWER_SUPPLY_PROP_IS_CHARGING:
            return true;
        default:
            return false;
    }
}

static error_t get_property(Device* device, PowerSupplyProperty property, PowerSupplyPropertyValue* out_value) {
    if (!supports_property(device, property)) {
        return ERROR_NOT_SUPPORTED;
    }

    int millivolt = 0;
    if (read_battery_millivolt(device, &millivolt) != ERROR_NONE) {
        return ERROR_NOT_FOUND;
    }

    switch (property) {
        case POWER_SUPPLY_PROP_VOLTAGE:
            out_value->int_value = millivolt;
            return ERROR_NONE;
        case POWER_SUPPLY_PROP_CAPACITY: {
            uint8_t percentage = 0;
            if (read_register(device, REG_BATTERY_PERCENTAGE, &percentage) != ERROR_NONE || percentage > 100) {
                return ERROR_NOT_FOUND;
            }
            out_value->int_value = percentage;
            return ERROR_NONE;
        }
        case POWER_SUPPLY_PROP_IS_CHARGING: {
            uint8_t state = 0;
            if (read_register(device, REG_CHARGE_STATE, &state) != ERROR_NONE) {
                return ERROR_NOT_FOUND;
            }
            out_value->int_value = state == CHARGE_STATE_CHARGING ? 1 : 0;
            return ERROR_NONE;
        }
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

static bool supports_charge_control(Device*) { return false; }
static bool is_allowed_to_charge(Device*) { return false; }
static error_t set_allowed_to_charge(Device*, bool) { return ERROR_NOT_SUPPORTED; }
static bool supports_quick_charge(Device*) { return false; }
static bool is_quick_charge_enabled(Device*) { return false; }
static error_t set_quick_charge_enabled(Device*, bool) { return ERROR_NOT_SUPPORTED; }
static bool supports_power_off(Device*) { return false; }
static error_t power_off(Device*) { return ERROR_NOT_SUPPORTED; }

static constexpr PowerSupplyApi ELECROW_STC8_POWER_SUPPLY_API = {
    .supports_property = supports_property,
    .get_property = get_property,
    .supports_charge_control = supports_charge_control,
    .is_allowed_to_charge = is_allowed_to_charge,
    .set_allowed_to_charge = set_allowed_to_charge,
    .supports_quick_charge = supports_quick_charge,
    .is_quick_charge_enabled = is_quick_charge_enabled,
    .set_quick_charge_enabled = set_quick_charge_enabled,
    .supports_power_off = supports_power_off,
    .power_off = power_off,
};

static error_t start(Device* device) {
    check(device_get_type(device_get_parent(device)) == &I2C_CONTROLLER_TYPE);
    return ERROR_NONE;
}

static error_t stop(Device*) {
    return ERROR_NONE;
}

Driver elecrow_stc8_driver = {
    .name = "elecrow_stc8",
    .compatible = (const char*[]) { "elecrow,stc8", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &ELECROW_STC8_POWER_SUPPLY_API,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr
};

}
