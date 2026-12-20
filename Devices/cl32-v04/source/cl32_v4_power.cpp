// SPDX-License-Identifier: Apache-2.0
#include "cl32_v4_power.h"
#include "cl32_v4.h"

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/battery.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/log.h>
#include <tactility/module.h>

#include <new>

extern Module cl32_v04_module;

constexpr auto* TAG = "cl32-v4-power";

#define GET_CONFIG(device) (static_cast<const Cl32V4PowerConfig*>((device)->config))

constexpr uint8_t REG_POWER_CONTROL = 0x01;
// The state values that the core chip reports in REG_POWER_CONTROL. Power off is requested with the cut power bit.
constexpr uint8_t POWER_CONTROL_CUT_POWER = 0x80;
constexpr uint8_t POWER_STATE_ON = 0;
constexpr uint8_t POWER_STATE_USB_PLUGGED_IN = 1;
constexpr uint8_t POWER_STATE_CHARGING = 2;
constexpr uint8_t SUPPLY_VOLTAGE = 0x13;
constexpr uint8_t BATTERY_VOLTAGE = 0x14;
constexpr int MV_PER_LSB = 25;

// ---------------------------------------------------------------------------
// Power supply
// ---------------------------------------------------------------------------

static bool ps_supports_property(Device*, PowerSupplyProperty property) {
    return property == POWER_SUPPLY_PROP_VOLTAGE || property == POWER_SUPPLY_PROP_CAPACITY || property == POWER_SUPPLY_PROP_IS_CHARGING;
}

static error_t read_battery_mv(Device* chip_device, int* out_mv) {
    auto* i2c0 = device_get_parent(chip_device);
    uint8_t raw = 0;
    error_t error = i2c_controller_register8_get(i2c0, GET_CONFIG(chip_device)->address, BATTERY_VOLTAGE, &raw, CL32_V4_CORE_TIMEOUT);
    if (error != ERROR_NONE) {
        return error;
    }
    *out_mv = raw * MV_PER_LSB;
    return ERROR_NONE;
}

static error_t read_power_state(Device* chip_device, uint8_t* out_state) {
    auto* i2c0 = device_get_parent(chip_device);
    return i2c_controller_register8_get(i2c0, GET_CONFIG(chip_device)->address, REG_POWER_CONTROL, out_state, CL32_V4_CORE_TIMEOUT);
}

static error_t ps_get_property(Device* device, PowerSupplyProperty property, PowerSupplyPropertyValue* out_value) {
    if (property == POWER_SUPPLY_PROP_IS_CHARGING) {
        uint8_t state = POWER_STATE_ON;
        error_t error = read_power_state(device_get_parent(device), &state);
        if (error != ERROR_NONE) {
            return error;
        }
        // A plugged in USB cable alone isn't charging, as the battery can be full
        out_value->int_value = state == POWER_STATE_CHARGING ? 1 : 0;
        return ERROR_NONE;
    }

    if (property != POWER_SUPPLY_PROP_VOLTAGE && property != POWER_SUPPLY_PROP_CAPACITY) {
        return ERROR_NOT_SUPPORTED;
    }

    int battery_mv;
    error_t error = read_battery_mv(device_get_parent(device), &battery_mv);
    if (error != ERROR_NONE) {
        return error;
    }

    const auto* config = GET_CONFIG(device_get_parent(device));
    if (property == POWER_SUPPLY_PROP_VOLTAGE) {
        out_value->int_value = battery_mv;
        return ERROR_NONE;
    }
    return battery_get_capacity(config->monitored_battery, battery_mv, &out_value->int_value);
}

static bool ps_supports_charge_control(Device*) { return false; }
static bool ps_is_allowed_to_charge(Device*) { return false; }
static error_t ps_set_allowed_to_charge(Device*, bool) { return ERROR_NOT_SUPPORTED; }
static bool ps_supports_quick_charge(Device*) { return false; }
static bool ps_is_quick_charge_enabled(Device*) { return false; }
static error_t ps_set_quick_charge_enabled(Device*, bool) { return ERROR_NOT_SUPPORTED; }
static bool ps_supports_power_off(Device*) { return false; }
static error_t ps_power_off(Device*) { return ERROR_NOT_SUPPORTED; }

static constexpr PowerSupplyApi CL32_V4_POWER_SUPPLY_API = {
    .supports_property = ps_supports_property,
    .get_property = ps_get_property,
    .supports_charge_control = ps_supports_charge_control,
    .is_allowed_to_charge = ps_is_allowed_to_charge,
    .set_allowed_to_charge = ps_set_allowed_to_charge,
    .supports_quick_charge = ps_supports_quick_charge,
    .is_quick_charge_enabled = ps_is_quick_charge_enabled,
    .set_quick_charge_enabled = ps_set_quick_charge_enabled,
    .supports_power_off = ps_supports_power_off,
    .power_off = ps_power_off,
};

// Registered in cl32_v04_module's driver list so driver_bind() has a valid ->internal, but never
// matched against a devicetree node: wired up directly by pointer from cl32_v4_power_driver's start().
Driver cl32_v4_power_supply_driver = {
    .name = "cl32-v4-power-supply",
    .compatible = (const char*[]) { "cl32-v4-power-supply", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &CL32_V4_POWER_SUPPLY_API,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr
};

// ---------------------------------------------------------------------------
// Power controller
// ---------------------------------------------------------------------------

static bool pc_supports(Device*, PowerAction action) {
    return action == POWER_ACTION_POWER_OFF;
}

static error_t pc_request(Device* device, PowerAction action, uint32_t) {
    if (action != POWER_ACTION_POWER_OFF) {
        return ERROR_NOT_SUPPORTED;
    }
    auto* chip_device = device_get_parent(device);
    auto* i2c0 = device_get_parent(chip_device);
    return i2c_controller_register8_set_bits(i2c0, GET_CONFIG(chip_device)->address, REG_POWER_CONTROL, POWER_CONTROL_CUT_POWER, CL32_V4_CORE_TIMEOUT);
}

static constexpr PowerControllerApi CL32_V4_POWER_CONTROLLER_API = {
    .supports = pc_supports,
    .request = pc_request,
    .get_wake_sources = nullptr,
    .get_wake_cause = nullptr,
};

// Registered in cl32_v04_module's driver list so driver_bind() has a valid ->internal, but never
// matched against a devicetree node: wired up directly by pointer from cl32_v4_power_driver's start().
Driver cl32_v4_power_controller_driver = {
    .name = "cl32-v4-power-controller",
    .compatible = (const char*[]) { "cl32-v4-power-controller", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &CL32_V4_POWER_CONTROLLER_API,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr
};

// ---------------------------------------------------------------------------
// Child devices
// ---------------------------------------------------------------------------

static error_t create_child(Device* parent, const char* name, Driver* driver, Device*& out_child) {
    auto* child = new(std::nothrow) Device { .address = 0, .name = name, .config = nullptr, .parent = nullptr, .flags = 0, .internal = nullptr };
    if (child == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    error_t error = device_construct(child);
    if (error != ERROR_NONE) {
        delete child;
        return error;
    }

    device_set_parent(child, parent);
    device_set_driver(child, driver);

    error = device_add(child);
    if (error != ERROR_NONE) {
        device_destruct(child);
        delete child;
        return error;
    }

    error = device_start(child);
    if (error != ERROR_NONE) {
        device_remove(child);
        device_destruct(child);
        delete child;
        return error;
    }

    out_child = child;
    return ERROR_NONE;
}

static void destroy_child(Device* child) {
    check(device_stop(child) == ERROR_NONE);
    check(device_remove(child) == ERROR_NONE);
    check(device_destruct(child) == ERROR_NONE);
    delete child;
}

// ---------------------------------------------------------------------------
// Chip driver
// ---------------------------------------------------------------------------

struct Cl32V4PowerInternal {
    Device* power_supply_device = nullptr;
    Device* power_controller_device = nullptr;
};

static error_t start(Device* device) {
    if (device_get_type(device_get_parent(device)) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    auto* internal = new(std::nothrow) Cl32V4PowerInternal();
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    error_t error = create_child(device, "cl32-v4-power-supply", &cl32_v4_power_supply_driver, internal->power_supply_device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to create power-supply device");
        delete internal;
        return error;
    }

    error = create_child(device, "cl32-v4-power-controller", &cl32_v4_power_controller_driver, internal->power_controller_device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to create power-controller device");
        destroy_child(internal->power_supply_device);
        delete internal;
        return error;
    }

    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<Cl32V4PowerInternal*>(device_get_driver_data(device));
    destroy_child(internal->power_controller_device);
    destroy_child(internal->power_supply_device);
    device_set_driver_data(device, nullptr);
    delete internal;
    return ERROR_NONE;
}

Driver cl32_v4_power_driver = {
    .name = "cl32-v4-power",
    .compatible = (const char*[]) { "cl32-v4-power", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};
