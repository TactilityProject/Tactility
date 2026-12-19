// SPDX-License-Identifier: Apache-2.0

// Battery service: the Battery Level of a peer becomes a power supply device

#include <tactility/drivers/ble_battery_internal.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <atomic>
#include <cstdio>

#define TAG "ble_battery"

extern "C" Driver ble_battery_power_supply_driver;

struct BleBattery {
    Device* peer = nullptr;
    Device device {};
    char name[32] {};
    uint16_t handle = 0;
    bool subscribed = false;
    bool added = false;
    std::atomic<int> level { 0 };
};

namespace {

constexpr uint16_t UUID_BATTERY_SERVICE = 0x180F;
constexpr uint16_t UUID_BATTERY_LEVEL = 0x2A19;
constexpr TickType_t GATT_TIMEOUT = pdMS_TO_TICKS(10000);

const BleGattCharacteristic* find_battery_level(Device* peer) {
    BleUuid uuid;
    ble_uuid_from_16(UUID_BATTERY_SERVICE, &uuid);
    const BleGattService* service = ble_peer_find_service(peer, &uuid);
    if (service == nullptr) {
        return nullptr;
    }
    ble_uuid_from_16(UUID_BATTERY_LEVEL, &uuid);
    return ble_gatt_service_find_characteristic(service, &uuid);
}

void set_level(BleBattery& battery, uint8_t value) {
    battery.level.store(value > 100 ? 100 : value);
}

BleBattery* get_battery(Device* device) {
    return static_cast<BleBattery*>(device_get_driver_data(device));
}

// region PowerSupplyApi

bool supports_property(Device*, PowerSupplyProperty property) {
    return property == POWER_SUPPLY_PROP_CAPACITY || property == POWER_SUPPLY_PROP_SCOPE;
}

error_t get_property(Device* device, PowerSupplyProperty property, PowerSupplyPropertyValue* out_value) {
    if (property == POWER_SUPPLY_PROP_SCOPE) {
        out_value->int_value = POWER_SUPPLY_SCOPE_DEVICE;
        return ERROR_NONE;
    }
    if (property != POWER_SUPPLY_PROP_CAPACITY) {
        return ERROR_NOT_SUPPORTED;
    }
    out_value->int_value = get_battery(device)->level.load();
    return ERROR_NONE;
}

bool supports_false(Device*) { return false; }
error_t set_not_supported(Device*, bool) { return ERROR_NOT_SUPPORTED; }
error_t power_off(Device*) { return ERROR_NOT_SUPPORTED; }

const PowerSupplyApi POWER_SUPPLY_API = {
    .supports_property = supports_property,
    .get_property = get_property,
    .supports_charge_control = supports_false,
    .is_allowed_to_charge = supports_false,
    .set_allowed_to_charge = set_not_supported,
    .supports_quick_charge = supports_false,
    .is_quick_charge_enabled = supports_false,
    .set_quick_charge_enabled = set_not_supported,
    .supports_power_off = supports_false,
    .power_off = power_off,
};

// endregion

} // namespace

error_t ble_battery_add_start(Device* peer, BleBattery** out_battery) {
    const BleGattCharacteristic* characteristic = find_battery_level(peer);
    if (characteristic == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    uint8_t value = 0;
    size_t length = 0;
    error_t error = ble_peer_read(peer, characteristic->handle, &value, sizeof(value), &length, GATT_TIMEOUT);
    if (error != ERROR_NONE || length < 1) {
        LOG_W(TAG, "Failed to read the battery level of %s", peer->name);
        return error != ERROR_NONE ? error : ERROR_RESOURCE;
    }

    auto* battery = tt::newObject<BleBattery>();
    if (battery == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    battery->peer = peer;
    battery->handle = characteristic->handle;
    set_level(*battery, value);
    // Without notifications the level stays at the value that was read
    if ((characteristic->properties & BLE_GATT_PROPERTY_NOTIFY) != 0) {
        battery->subscribed = ble_peer_set_notify(peer, battery->handle, true, GATT_TIMEOUT) == ERROR_NONE;
        if (!battery->subscribed) {
            LOG_W(TAG, "Failed to subscribe to the battery level of %s", peer->name);
        }
    }

    snprintf(battery->name, sizeof(battery->name), "%s_battery", peer->name);
    battery->device.name = battery->name;
    error = device_construct(&battery->device);
    if (error == ERROR_NONE) {
        device_set_driver_data(&battery->device, battery);
        device_set_parent(&battery->device, peer);
        device_set_driver(&battery->device, &ble_battery_power_supply_driver);
        error = device_add(&battery->device);
        if (error == ERROR_NONE) {
            error = device_start(&battery->device);
            if (error != ERROR_NONE) {
                device_remove(&battery->device);
            }
        }
        if (error != ERROR_NONE) {
            device_destruct(&battery->device);
        }
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to add %s: %s", battery->name, error_to_string(error));
        if (battery->subscribed) {
            ble_peer_set_notify(peer, battery->handle, false, GATT_TIMEOUT);
        }
        tt::deleteObject(battery);
        return error;
    }
    battery->added = true;
    *out_battery = battery;
    return ERROR_NONE;
}

bool ble_battery_on_notify(BleBattery* battery, uint16_t handle, const uint8_t* data, size_t length) {
    if (handle != battery->handle) {
        return false;
    }
    if (length >= 1) {
        set_level(*battery, data[0]);
    }
    return true;
}

error_t ble_battery_stop_remove(BleBattery* battery) {
    if (battery->added) {
        // A retry after ERROR_RESOURCE_BUSY finds the device removed already
        if (device_is_added(&battery->device)) {
            error_t error = device_stop(&battery->device);
            if (error == ERROR_NONE) {
                error = device_remove(&battery->device);
            }
            if (error != ERROR_NONE) {
                return error;
            }
        }
        const error_t error = device_destruct(&battery->device);
        if (error != ERROR_NONE) {
            LOG_W(TAG, "Failed to remove %s: %s", battery->name, error_to_string(error));
            return error;
        }
        battery->added = false;
    }
    if (battery->subscribed && ble_peer_is_connected(battery->peer)) {
        ble_peer_set_notify(battery->peer, battery->handle, false, GATT_TIMEOUT);
    }
    tt::deleteObject(battery);
    return ERROR_NONE;
}

extern "C" {

static void on_notify(Device* device, uint16_t handle, const uint8_t* data, size_t length) {
    ble_battery_on_notify(get_battery(device), handle, data, length);
}

static error_t start_device(Device* device) {
    BleBattery* battery = nullptr;
    const error_t error = ble_battery_add_start(device, &battery);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_driver_data(device, battery);
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    const error_t error = ble_battery_stop_remove(get_battery(device));
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_driver_data(device, nullptr);
    return ERROR_NONE;
}

static const BlePeerDriverApi BLE_BATTERY_API = {
    .on_notify = on_notify,
};

Driver ble_battery_driver = {
    .name = "ble_battery",
    .compatible = (const char*[]) { BLE_PEER_COMPATIBLE_SERVICE_PREFIX "180f", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &BLE_BATTERY_API,
    .device_type = &BLE_PEER_TYPE,
    .internal = nullptr,
};

Driver ble_battery_power_supply_driver = {
    .name = "ble_battery_power_supply",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &POWER_SUPPLY_API,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr,
};

} // extern "C"
