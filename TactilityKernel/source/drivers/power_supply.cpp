// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/power_supply.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#define POWER_SUPPLY_DRIVER_API(driver) ((PowerSupplyApi*)driver->api)

extern "C" {

bool power_supply_supports_property(Device* device, PowerSupplyProperty property) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->supports_property(device, property);
}

bool power_supply_powers_system(Device* device) {
    PowerSupplyPropertyValue scope;
    return !power_supply_supports_property(device, POWER_SUPPLY_PROP_SCOPE) ||
           power_supply_get_property(device, POWER_SUPPLY_PROP_SCOPE, &scope) != ERROR_NONE ||
           scope.int_value != POWER_SUPPLY_SCOPE_DEVICE;
}

error_t power_supply_get_property(Device* device, PowerSupplyProperty property, union PowerSupplyPropertyValue* out_value) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->get_property(device, property, out_value);
}

bool power_supply_supports_charge_control(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->supports_charge_control(device);
}

bool power_supply_is_allowed_to_charge(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->is_allowed_to_charge(device);
}

error_t power_supply_set_allowed_to_charge(Device* device, bool allowed) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->set_allowed_to_charge(device, allowed);
}

bool power_supply_supports_quick_charge(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->supports_quick_charge(device);
}

bool power_supply_is_quick_charge_enabled(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->is_quick_charge_enabled(device);
}

error_t power_supply_set_quick_charge_enabled(Device* device, bool enabled) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return POWER_SUPPLY_DRIVER_API(driver)->set_quick_charge_enabled(device, enabled);
}

bool power_supply_supports_power_output(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    const auto* api = POWER_SUPPLY_DRIVER_API(driver);
    return api->supports_power_output != nullptr && api->supports_power_output(device);
}

bool power_supply_is_power_output_enabled(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    const auto* driver = device_get_driver(device);
    const auto* api = POWER_SUPPLY_DRIVER_API(driver);
    if (api->is_power_output_enabled == nullptr) return false;
    return api->is_power_output_enabled(device);
}

error_t power_supply_set_power_output_enabled(Device* device, bool enabled) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    const auto* api = POWER_SUPPLY_DRIVER_API(driver);
    if (api->set_power_output_enabled == nullptr) return ERROR_NOT_SUPPORTED;
    return api->set_power_output_enabled(device, enabled);
}

const DeviceType POWER_SUPPLY_TYPE {
    .name = "power_supply"
};

}
