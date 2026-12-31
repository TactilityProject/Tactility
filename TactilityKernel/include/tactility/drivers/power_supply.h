// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <tactility/device.h>
#include <tactility/error.h>

/**
 * @brief Properties that a power supply device can report.
 */
enum PowerSupplyProperty {
    /** [0, 1]: whether the battery is currently charging */
    POWER_SUPPLY_PROP_IS_CHARGING,
    /** mA: battery current, positive while charging, negative while discharging */
    POWER_SUPPLY_PROP_CURRENT,
    /** mV: battery voltage */
    POWER_SUPPLY_PROP_VOLTAGE,
    /** [0, 100]: battery charge level */
    POWER_SUPPLY_PROP_CAPACITY,
    /** PowerSupplyScope: what the supply powers. A supply without it powers the system. */
    POWER_SUPPLY_PROP_SCOPE,
};

enum PowerSupplyScope {
    /** Powers this device */
    POWER_SUPPLY_SCOPE_SYSTEM,
    /** Powers a connected device, such as a Bluetooth keyboard */
    POWER_SUPPLY_SCOPE_DEVICE,
};

/**
 * @brief Holds the value of a single power supply property.
 */
union PowerSupplyPropertyValue {
    int int_value;
};

/**
 * @brief API for power supply drivers.
 *
 * @note supports_charge_control() and supports_quick_charge() gate
 * their respective functions: when a capability is not supported, the driver's implementation
 * of the related getter/setter is expected to be a NO-OP (getters returning false/0).
 */
struct PowerSupplyApi {
    /**
     * @brief Checks whether a property is supported by this device.
     * @param[in] device the power supply device
     * @param[in] property the property to check
     * @return true if the property is supported
     */
    bool (*supports_property)(struct Device* device, enum PowerSupplyProperty property);

    /**
     * @brief Gets the current value of a property.
     * @param[in] device the power supply device
     * @param[in] property the property to read
     * @param[out] out_value the property value
     * @retval ERROR_NOT_SUPPORTED when the property is not supported
     * @retval ERROR_NOT_FOUND when the property is (temporarily) not available
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*get_property)(struct Device* device, enum PowerSupplyProperty property, union PowerSupplyPropertyValue* out_value);

    /**
     * @brief Checks whether this device supports enabling/disabling charging.
     */
    bool (*supports_charge_control)(struct Device* device);

    /**
     * @brief Checks whether charging is currently allowed.
     */
    bool (*is_allowed_to_charge)(struct Device* device);

    /**
     * @brief Enables or disables charging.
     * @retval ERROR_NOT_SUPPORTED when charge control is not supported
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*set_allowed_to_charge)(struct Device* device, bool allowed);

    /**
     * @brief Checks whether this device supports quick charging.
     */
    bool (*supports_quick_charge)(struct Device* device);

    /**
     * @brief Checks whether quick charging is currently enabled.
     */
    bool (*is_quick_charge_enabled)(struct Device* device);

    /**
     * @brief Enables or disables quick charging.
     * @retval ERROR_NOT_SUPPORTED when quick charging is not supported
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*set_quick_charge_enabled)(struct Device* device, bool enabled);

    /**
     * @brief Checks whether this device supports enabling/disabling a power output (e.g. a 5V rail).
     * Optional: NULL means not supported.
     */
    bool (*supports_power_output)(struct Device* device);

    /**
     * @brief Checks whether the power output is currently enabled.
     */
    bool (*is_power_output_enabled)(struct Device* device);

    /**
     * @brief Enables or disables the power output.
     * @retval ERROR_NOT_SUPPORTED when power output control is not supported
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*set_power_output_enabled)(struct Device* device, bool enabled);
};

/**
 * @brief Checks whether a property is supported using the specified power supply device.
 */
bool power_supply_supports_property(struct Device* device, enum PowerSupplyProperty property);

/** @return true unless the supply reports POWER_SUPPLY_SCOPE_DEVICE */
bool power_supply_powers_system(struct Device* device);

/**
 * @brief Gets the current value of a property using the specified power supply device.
 */
error_t power_supply_get_property(struct Device* device, enum PowerSupplyProperty property, union PowerSupplyPropertyValue* out_value);

/**
 * @brief Checks whether the specified power supply device supports enabling/disabling charging.
 */
bool power_supply_supports_charge_control(struct Device* device);

/**
 * @brief Checks whether charging is currently allowed on the specified power supply device.
 */
bool power_supply_is_allowed_to_charge(struct Device* device);

/**
 * @brief Enables or disables charging on the specified power supply device.
 */
error_t power_supply_set_allowed_to_charge(struct Device* device, bool allowed);

/**
 * @brief Checks whether the specified power supply device supports quick charging.
 */
bool power_supply_supports_quick_charge(struct Device* device);

/**
 * @brief Checks whether quick charging is currently enabled on the specified power supply device.
 */
bool power_supply_is_quick_charge_enabled(struct Device* device);

/**
 * @brief Enables or disables quick charging on the specified power supply device.
 */
error_t power_supply_set_quick_charge_enabled(struct Device* device, bool enabled);

/**
 * @brief Checks whether the specified power supply device supports controlling a power output.
 */
bool power_supply_supports_power_output(struct Device* device);

/**
 * @brief Checks whether the power output of the specified power supply device is enabled.
 */
bool power_supply_is_power_output_enabled(struct Device* device);

/**
 * @brief Enables or disables the power output of the specified power supply device.
 */
error_t power_supply_set_power_output_enabled(struct Device* device, bool enabled);

extern const struct DeviceType POWER_SUPPLY_TYPE;

#ifdef __cplusplus
}
#endif
