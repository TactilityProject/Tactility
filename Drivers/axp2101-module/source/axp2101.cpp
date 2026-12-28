// SPDX-License-Identifier: Apache-2.0
#include <drivers/axp2101.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/log.h>

#include <new>

#define TAG "AXP2101"
#define GET_CONFIG(device) (static_cast<const Axp2101Config*>((device)->config))

/** Reference: https://github.com/lewisxhe/XPowersLib (AXP2101 register map and voltage-encoding formulas) */
static constexpr uint8_t REG_STATUS1 = 0x00U;              // bit5: VBUS good
static constexpr uint8_t REG_STATUS2 = 0x01U;               // bits[6:5]: charge status (1=charging), bit3: battery connected(?)
static constexpr uint8_t REG_COMMON_CONFIG = 0x10U;          // bit0: shutdown
static constexpr uint8_t REG_CHARGE_GAUGE_WDT_CTRL = 0x18U;  // bit1: charge enable
static constexpr uint8_t REG_ADC_DATA_RESULT0 = 0x34U;       // battery voltage, high 5 bits
static constexpr uint8_t REG_ADC_DATA_RESULT1 = 0x35U;       // battery voltage, low 8 bits
static constexpr uint8_t REG_ADC_DATA_RESULT4 = 0x38U;       // VBUS voltage, high 6 bits
static constexpr uint8_t REG_ADC_DATA_RESULT5 = 0x39U;       // VBUS voltage, low 8 bits
static constexpr uint8_t REG_BATTERY_PERCENT = 0xA4U;        // bits[6:0]: battery percentage from the fuel gauge
static constexpr uint8_t REG_DC_ONOFF_DVM_CTRL = 0x80U;      // bits0-4: DCDC1-5 enable
static constexpr uint8_t REG_DC_VOL0_CTRL = 0x82U;           // DCDC1 voltage; DCDC2-5 follow at +1..+4
static constexpr uint8_t REG_LDO_ONOFF_CTRL0 = 0x90U;        // bits0-7: ALDO1-4, BLDO1-2, CPUSLDO, DLDO1 enable
static constexpr uint8_t REG_LDO_ONOFF_CTRL1 = 0x91U;        // bit0: DLDO2 enable
static constexpr uint8_t REG_LDO_VOL0_CTRL = 0x92U;          // ALDO1 voltage; remaining LDOs follow at +1..+8
static constexpr uint8_t REG_ADC_CHANNEL_CTRL = 0x30U;       // bit0: battery voltage, bit2: VBUS voltage

static constexpr uint8_t BIT_VBUS_GOOD = 1U << 5U;
static constexpr uint8_t BIT_SHUTDOWN = 1U << 0U;
static constexpr uint8_t BIT_CHARGE_ENABLED = 1U << 1U;

static constexpr TickType_t TIMEOUT = pdMS_TO_TICKS(50);

extern "C" {

// region Voltage encoding

struct Axp2101VoltRange {
    uint16_t min;
    uint16_t max;
    uint16_t step;
    uint8_t code_base;
};

/** Validates millivolts against a single known range and encodes it. No search: caller has
 *  already picked which range applies (e.g. by channel). */
static error_t encode_single_range(uint16_t millivolts, const Axp2101VoltRange& range, uint8_t* out_code) {
    if (millivolts < range.min || millivolts > range.max || (millivolts - range.min) % range.step != 0U) {
        return ERROR_INVALID_ARGUMENT;
    }
    *out_code = static_cast<uint8_t>(range.code_base + (millivolts - range.min) / range.step);
    return ERROR_NONE;
}

/** Finds which of several (possibly non-contiguous) sub-ranges of a single channel contains
 *  millivolts, and encodes it. Only meaningful when ranges all belong to the SAME channel
 *  (e.g. DCDC3's three piecewise sub-ranges) - never pass ranges from different channels,
 *  since their spans can legitimately overlap and this would silently pick the first match. */
static error_t encode_ranged_voltage(uint16_t millivolts, const Axp2101VoltRange* ranges, size_t range_count, uint8_t* out_code) {
    for (size_t i = 0; i < range_count; i++) {
        if (millivolts >= ranges[i].min && millivolts <= ranges[i].max) {
            return encode_single_range(millivolts, ranges[i], out_code);
        }
    }
    return ERROR_INVALID_ARGUMENT;
}

static error_t write_masked_register(Device* device, uint8_t reg, uint8_t preserve_mask, uint8_t code) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;

    if (preserve_mask == 0U) {
        return i2c_controller_register8_set(parent, address, reg, code, TIMEOUT);
    }

    uint8_t value;
    error_t err = i2c_controller_register8_get(parent, address, reg, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    value = static_cast<uint8_t>((value & preserve_mask) | code);
    return i2c_controller_register8_set(parent, address, reg, value, TIMEOUT);
}

// endregion

// region DCDC

static error_t get_dcdc_enable_bit(Axp2101Dcdc dcdc, uint8_t* bit) {
    if (dcdc < AXP2101_DCDC1 || dcdc > AXP2101_DCDC5) {
        return ERROR_INVALID_ARGUMENT;
    }
    *bit = static_cast<uint8_t>(1U << dcdc);
    return ERROR_NONE;
}

error_t axp2101_is_dcdc_enabled(Device* device, Axp2101Dcdc dcdc, bool* enabled) {
    uint8_t bit;
    error_t err = get_dcdc_enable_bit(dcdc, &bit);
    if (err != ERROR_NONE) {
        return err;
    }

    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t value;
    err = i2c_controller_register8_get(parent, address, REG_DC_ONOFF_DVM_CTRL, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }

    *enabled = (value & bit) != 0U;
    return ERROR_NONE;
}

error_t axp2101_set_dcdc_enabled(Device* device, Axp2101Dcdc dcdc, bool enabled) {
    uint8_t bit;
    error_t err = get_dcdc_enable_bit(dcdc, &bit);
    if (err != ERROR_NONE) {
        return err;
    }

    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    if (enabled) {
        return i2c_controller_register8_set_bits(parent, address, REG_DC_ONOFF_DVM_CTRL, bit, TIMEOUT);
    } else {
        return i2c_controller_register8_reset_bits(parent, address, REG_DC_ONOFF_DVM_CTRL, bit, TIMEOUT);
    }
}

error_t axp2101_set_dcdc_voltage(Device* device, Axp2101Dcdc dcdc, uint16_t millivolts) {
    uint8_t reg = static_cast<uint8_t>(REG_DC_VOL0_CTRL + dcdc);
    uint8_t code;
    error_t err;

    switch (dcdc) {
        case AXP2101_DCDC1: {
            static constexpr Axp2101VoltRange ranges[] = { { 1500, 3400, 100, 0 } };
            err = encode_ranged_voltage(millivolts, ranges, 1, &code);
            if (err != ERROR_NONE) {
                return err;
            }
            return write_masked_register(device, reg, 0x00U, code);
        }
        case AXP2101_DCDC2: {
            static constexpr Axp2101VoltRange ranges[] = { { 500, 1200, 10, 0 }, { 1220, 1540, 20, 71 } };
            err = encode_ranged_voltage(millivolts, ranges, 2, &code);
            if (err != ERROR_NONE) {
                return err;
            }
            return write_masked_register(device, reg, 0x80U, code);
        }
        case AXP2101_DCDC3: {
            static constexpr Axp2101VoltRange ranges[] = { { 500, 1200, 10, 0 }, { 1220, 1540, 20, 71 }, { 1600, 3400, 100, 88 } };
            err = encode_ranged_voltage(millivolts, ranges, 3, &code);
            if (err != ERROR_NONE) {
                return err;
            }
            return write_masked_register(device, reg, 0x80U, code);
        }
        case AXP2101_DCDC4: {
            static constexpr Axp2101VoltRange ranges[] = { { 500, 1200, 10, 0 }, { 1220, 1840, 20, 71 } };
            err = encode_ranged_voltage(millivolts, ranges, 2, &code);
            if (err != ERROR_NONE) {
                return err;
            }
            return write_masked_register(device, reg, 0x80U, code);
        }
        case AXP2101_DCDC5: {
            // DCDC5 datasheet quirk: 1200mV maps to a fixed out-of-sequence code, distinct
            // from the linear 1400-3700mV range (see XPowersLib's setDC5Voltage()).
            if (millivolts == 1200U) {
                return write_masked_register(device, reg, 0xE0U, 0x19U);
            }
            static constexpr Axp2101VoltRange ranges[] = { { 1400, 3700, 100, 0 } };
            err = encode_ranged_voltage(millivolts, ranges, 1, &code);
            if (err != ERROR_NONE) {
                return err;
            }
            return write_masked_register(device, reg, 0xE0U, code);
        }
    }
    return ERROR_INVALID_ARGUMENT;
}

// endregion

// region LDO

static error_t get_ldo_enable_location(Axp2101Ldo ldo, uint8_t* reg, uint8_t* bit) {
    if (ldo < AXP2101_ALDO1 || ldo > AXP2101_DLDO2) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (ldo == AXP2101_DLDO2) {
        *reg = REG_LDO_ONOFF_CTRL1;
        *bit = 1U << 0U;
    } else {
        *reg = REG_LDO_ONOFF_CTRL0;
        *bit = static_cast<uint8_t>(1U << ldo);
    }
    return ERROR_NONE;
}

error_t axp2101_is_ldo_enabled(Device* device, Axp2101Ldo ldo, bool* enabled) {
    uint8_t reg, bit;
    error_t err = get_ldo_enable_location(ldo, &reg, &bit);
    if (err != ERROR_NONE) {
        return err;
    }

    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t value;
    err = i2c_controller_register8_get(parent, address, reg, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }

    *enabled = (value & bit) != 0U;
    return ERROR_NONE;
}

error_t axp2101_set_ldo_enabled(Device* device, Axp2101Ldo ldo, bool enabled) {
    uint8_t reg, bit;
    error_t err = get_ldo_enable_location(ldo, &reg, &bit);
    if (err != ERROR_NONE) {
        return err;
    }

    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    if (enabled) {
        return i2c_controller_register8_set_bits(parent, address, reg, bit, TIMEOUT);
    } else {
        return i2c_controller_register8_reset_bits(parent, address, reg, bit, TIMEOUT);
    }
}

error_t axp2101_set_ldo_voltage(Device* device, Axp2101Ldo ldo, uint16_t millivolts) {
    if (ldo < AXP2101_ALDO1 || ldo > AXP2101_DLDO2) {
        return ERROR_INVALID_ARGUMENT;
    }

    static constexpr Axp2101VoltRange LDO_RANGE[] = {
        { 500, 3500, 100, 0 }, // ALDO1
        { 500, 3500, 100, 0 }, // ALDO2
        { 500, 3500, 100, 0 }, // ALDO3
        { 500, 3500, 100, 0 }, // ALDO4
        { 500, 3500, 100, 0 }, // BLDO1
        { 500, 3500, 100, 0 }, // BLDO2
        { 500, 1400, 50, 0 },  // CPUSLDO
        { 500, 3400, 100, 0 }, // DLDO1
        { 500, 3400, 100, 0 }, // DLDO2
    };

    uint8_t code;
    error_t err = encode_single_range(millivolts, LDO_RANGE[ldo], &code);
    if (err != ERROR_NONE) {
        LOG_E(TAG, "Failed to encode %u mV", millivolts);
        return err;
    }

    uint8_t reg = static_cast<uint8_t>(REG_LDO_VOL0_CTRL + ldo);
    return write_masked_register(device, reg, 0xE0U, code);
}

// endregion

error_t axp2101_get_battery_voltage(Device* device, uint16_t* millivolts) {
    bool connected;
    error_t err = axp2101_is_battery_connected(device, &connected);
    if (err != ERROR_NONE) {
        return err;
    }
    if (!connected) {
        *millivolts = 0;
        return ERROR_NONE;
    }

    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t high, low;
    err = i2c_controller_register8_get(parent, address, REG_ADC_DATA_RESULT0, &high, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    err = i2c_controller_register8_get(parent, address, REG_ADC_DATA_RESULT1, &low, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    *millivolts = static_cast<uint16_t>(((high & 0x1FU) << 8U) | low);
    return ERROR_NONE;
}

error_t axp2101_is_battery_connected(Device* device, bool* connected) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t value;
    error_t err = i2c_controller_register8_get(parent, address, REG_STATUS1, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    *connected = (value & (1U << 3U)) != 0U;
    return ERROR_NONE;
}

error_t axp2101_is_vbus_present(Device* device, bool* present) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t value;
    error_t err = i2c_controller_register8_get(parent, address, REG_STATUS1, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    *present = (value & BIT_VBUS_GOOD) != 0U;
    return ERROR_NONE;
}

error_t axp2101_get_vbus_voltage(Device* device, uint16_t* millivolts) {
    bool present;
    error_t err = axp2101_is_vbus_present(device, &present);
    if (err != ERROR_NONE) {
        return err;
    }
    if (!present) {
        *millivolts = 0;
        return ERROR_NONE;
    }

    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t high, low;
    err = i2c_controller_register8_get(parent, address, REG_ADC_DATA_RESULT4, &high, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    err = i2c_controller_register8_get(parent, address, REG_ADC_DATA_RESULT5, &low, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    *millivolts = static_cast<uint16_t>(((high & 0x3FU) << 8U) | low);
    return ERROR_NONE;
}

error_t axp2101_is_charging(Device* device, bool* charging) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t value;
    error_t err = i2c_controller_register8_get(parent, address, REG_STATUS2, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    *charging = ((value >> 5U) & 0x03U) == 0x01U;
    return ERROR_NONE;
}

error_t axp2101_is_charge_enabled(Device* device, bool* enabled) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    uint8_t value;
    error_t err = i2c_controller_register8_get(parent, address, REG_CHARGE_GAUGE_WDT_CTRL, &value, TIMEOUT);
    if (err != ERROR_NONE) {
        return err;
    }
    *enabled = (value & BIT_CHARGE_ENABLED) != 0U;
    return ERROR_NONE;
}

error_t axp2101_set_charge_enabled(Device* device, bool enabled) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    if (enabled) {
        return i2c_controller_register8_set_bits(parent, address, REG_CHARGE_GAUGE_WDT_CTRL, BIT_CHARGE_ENABLED, TIMEOUT);
    } else {
        return i2c_controller_register8_reset_bits(parent, address, REG_CHARGE_GAUGE_WDT_CTRL, BIT_CHARGE_ENABLED, TIMEOUT);
    }
}

error_t axp2101_power_off(Device* device) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    return i2c_controller_register8_set_bits(parent, address, REG_COMMON_CONFIG, BIT_SHUTDOWN, TIMEOUT);
}

// region Power supply child device

static bool ps_supports_property(Device*, PowerSupplyProperty property) {
    return property == POWER_SUPPLY_PROP_IS_CHARGING || property == POWER_SUPPLY_PROP_VOLTAGE || property == POWER_SUPPLY_PROP_CAPACITY;
}

static error_t ps_get_property(Device* device, PowerSupplyProperty property, PowerSupplyPropertyValue* out_value) {
    // device_get_parent() here is the axp2101 device itself (this child's parent), not the I2C bus.
    auto* axp2101_device = device_get_parent(device);

    switch (property) {
        case POWER_SUPPLY_PROP_IS_CHARGING: {
            bool charging;
            error_t err = axp2101_is_charging(axp2101_device, &charging);
            if (err != ERROR_NONE) {
                return err;
            }
            out_value->int_value = charging ? 1 : 0;
            return ERROR_NONE;
        }
        case POWER_SUPPLY_PROP_VOLTAGE: {
            uint16_t millivolts;
            error_t err = axp2101_get_battery_voltage(axp2101_device, &millivolts);
            if (err != ERROR_NONE) {
                return err;
            }
            out_value->int_value = millivolts;
            return ERROR_NONE;
        }
        case POWER_SUPPLY_PROP_CAPACITY: {
            auto* parent = device_get_parent(axp2101_device);
            uint8_t percent;
            error_t err = i2c_controller_register8_get(parent, GET_CONFIG(axp2101_device)->address, REG_BATTERY_PERCENT, &percent, TIMEOUT);
            if (err != ERROR_NONE) {
                return err;
            }
            out_value->int_value = percent & 0x7FU;
            return ERROR_NONE;
        }
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

static bool ps_supports_charge_control(Device*) { return true; }

static bool ps_is_allowed_to_charge(Device* device) {
    bool enabled = false;
    axp2101_is_charge_enabled(device_get_parent(device), &enabled);
    return enabled;
}

static error_t ps_set_allowed_to_charge(Device* device, bool allowed) {
    return axp2101_set_charge_enabled(device_get_parent(device), allowed);
}

static bool ps_supports_quick_charge(Device*) { return false; }
static bool ps_is_quick_charge_enabled(Device*) { return false; }
static error_t ps_set_quick_charge_enabled(Device*, bool) { return ERROR_NOT_SUPPORTED; }
static bool ps_supports_power_off(Device*) { return false; }
static error_t ps_power_off(Device*) { return ERROR_NOT_SUPPORTED; }

static constexpr PowerSupplyApi AXP2101_POWER_SUPPLY_API = {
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

// Registered (driver_construct_add() in module.cpp) so driver_bind() has a valid ->internal,
// but never matched against a devicetree node: axp2101_driver wires it up directly by pointer.
Driver axp2101_power_supply_driver = {
    .name = "axp2101-power-supply",
    .compatible = (const char*[]) { "axp2101-power-supply", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &AXP2101_POWER_SUPPLY_API,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr
};

// endregion

// region Power controller child device

static bool pc_supports(Device*, PowerAction action) {
    return action == POWER_ACTION_POWER_OFF;
}

static error_t pc_request(Device* device, PowerAction action, uint32_t) {
    if (action != POWER_ACTION_POWER_OFF) {
        return ERROR_NOT_SUPPORTED;
    }
    return axp2101_power_off(device_get_parent(device));
}

static constexpr PowerControllerApi AXP2101_POWER_CONTROLLER_API = {
    .supports = pc_supports,
    .request = pc_request,
    .get_wake_sources = nullptr,
    .get_wake_cause = nullptr,
};

Driver axp2101_power_controller_driver = {
    .name = "axp2101-power-controller",
    .compatible = (const char*[]) { "axp2101-power-controller", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &AXP2101_POWER_CONTROLLER_API,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr
};

// endregion

// region Child devices

struct Axp2101Internal {
    Device* power_supply_device = nullptr;
    Device* power_controller_device = nullptr;
};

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

// endregion

static error_t start(Device* device) {
    auto* parent = device_get_parent(device);
    check(device_get_type(parent) == &I2C_CONTROLLER_TYPE);

    auto address = GET_CONFIG(device)->address;
    // Battery/VBUS voltage ADC channels are off by default; axp2101_get_battery_voltage()
    // and axp2101_get_vbus_voltage() need them on to read anything but 0.
    error_t error = i2c_controller_register8_set_bits(parent, address, REG_ADC_CHANNEL_CTRL, (1U << 0U) | (1U << 2U), TIMEOUT);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to enable battery/VBUS ADC channels");
        return error;
    }

    // All 9 LDO channels: voltage and enable states are applied independently if configured.
    // Boards that need it enable/voltage-set the channel via config instead of per-board imperative code.
    // Order matches enum Axp2101Ldo.
    static constexpr Axp2101Ldo LDO_CHANNELS[9] = {
        AXP2101_ALDO1, AXP2101_ALDO2, AXP2101_ALDO3, AXP2101_ALDO4,
        AXP2101_BLDO1, AXP2101_BLDO2, AXP2101_CPUSLDO, AXP2101_DLDO1, AXP2101_DLDO2,
    };
    static constexpr const char* LDO_NAMES[9] = {
        "ALDO1", "ALDO2", "ALDO3", "ALDO4", "BLDO1", "BLDO2", "CPUSLDO", "DLDO1", "DLDO2",
    };
    const auto* config = GET_CONFIG(device);
    const uint16_t ldo_millivolts[9] = {
        config->aldo1_millivolt, config->aldo2_millivolt, config->aldo3_millivolt, config->aldo4_millivolt,
        config->bldo1_millivolt, config->bldo2_millivolt, config->cpusldo_millivolt,
        config->dldo1_millivolt, config->dldo2_millivolt,
    };
    const bool ldo_enabled[9] = {
        config->aldo1_enabled, config->aldo2_enabled, config->aldo3_enabled, config->aldo4_enabled,
        config->bldo1_enabled, config->bldo2_enabled, config->cpusldo_enabled,
        config->dldo1_enabled, config->dldo2_enabled,
    };
    for (size_t i = 0; i < 9; i++) {
        if (ldo_millivolts[i] != 0) {
            error_t err = axp2101_set_ldo_voltage(device, LDO_CHANNELS[i], ldo_millivolts[i]);
            if (err != ERROR_NONE) {
                LOG_E(TAG, "Failed to set %s voltage", LDO_NAMES[i]);
                return err;
            }
        }

        if (ldo_enabled[i]) {
            error_t err = axp2101_set_ldo_enabled(device, LDO_CHANNELS[i], true);
            if (err != ERROR_NONE) {
                LOG_E(TAG, "Failed to enable %s", LDO_NAMES[i]);
                return err;
            }
        }
    }

    auto* internal = new(std::nothrow) Axp2101Internal();
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    error = create_child(device, "axp2101-power-supply", &axp2101_power_supply_driver, internal->power_supply_device);
    if (error != ERROR_NONE) {
        delete internal;
        return error;
    }

    error = create_child(device, "axp2101-power-controller", &axp2101_power_controller_driver, internal->power_controller_device);
    if (error != ERROR_NONE) {
        destroy_child(internal->power_supply_device);
        delete internal;
        return error;
    }

    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<Axp2101Internal*>(device_get_driver_data(device));
    destroy_child(internal->power_controller_device);
    destroy_child(internal->power_supply_device);
    device_set_driver_data(device, nullptr);
    delete internal;
    return ERROR_NONE;
}

Driver axp2101_driver = {
    .name = "axp2101",
    .compatible = (const char*[]) { "x-powers,axp2101", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr
};

}
