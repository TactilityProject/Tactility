// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/ble_peer.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <iterator>

#define TAG "ble_peer"

namespace {

// 0000xxxx-0000-1000-8000-00805f9b34fb in little endian
constexpr uint8_t BASE_UUID[16] = {
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
    0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
constexpr size_t SHORT_UUID_OFFSET = 12;

const BlePeerConfig* get_config(Device* device) {
    return static_cast<const BlePeerConfig*>(device->config);
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/** Parses hex digits into bytes, most significant first, skipping dashes at the positions of a 128-bit UUID */
bool parse_hex(const char* text, uint8_t* out, size_t byte_count) {
    constexpr size_t DASH_DIGITS[] = { 8, 12, 16, 20 };
    size_t digits = 0;
    size_t dashes = 0;
    for (const char* p = text; *p != '\0'; p++) {
        if (*p == '-') {
            if (byte_count != 16 || dashes >= std::size(DASH_DIGITS) || digits != DASH_DIGITS[dashes]) {
                return false;
            }
            dashes++;
            continue;
        }
        const int value = hex_value(*p);
        if (value < 0 || digits >= byte_count * 2) {
            return false;
        }
        if (digits % 2 == 0) {
            out[digits / 2] = static_cast<uint8_t>(value << 4);
        } else {
            out[digits / 2] |= static_cast<uint8_t>(value);
        }
        digits++;
    }
    return digits == byte_count * 2;
}

Driver* find_driver_for_service(const BleUuid& uuid) {
    char compatible[sizeof(BLE_PEER_COMPATIBLE_SERVICE_PREFIX) + BLE_UUID_STRING_LENGTH];
    strcpy(compatible, BLE_PEER_COMPATIBLE_SERVICE_PREFIX);
    ble_uuid_to_string(&uuid, compatible + strlen(BLE_PEER_COMPATIBLE_SERVICE_PREFIX));
    return driver_find_compatible(compatible);
}

// Services that many peers have next to their main one, such as Battery. Their drivers bind last.
constexpr uint16_t AUXILIARY_SERVICES[] = { 0x180F };

enum class ServiceRank { Vendor, Standard, Auxiliary };

ServiceRank get_rank(const BleUuid& uuid) {
    uint16_t short_uuid;
    if (!ble_uuid_to_16(&uuid, &short_uuid)) {
        return ServiceRank::Vendor;
    }
    for (uint16_t auxiliary : AUXILIARY_SERVICES) {
        if (short_uuid == auxiliary) {
            return ServiceRank::Auxiliary;
        }
    }
    return ServiceRank::Standard;
}

Driver* find_driver(const BlePeerConfig& config) {
    for (ServiceRank rank : { ServiceRank::Vendor, ServiceRank::Standard, ServiceRank::Auxiliary }) {
        for (size_t i = 0; i < config.service_count; i++) {
            if (get_rank(config.services[i].uuid) == rank) {
                if (Driver* driver = find_driver_for_service(config.services[i].uuid)) {
                    return driver;
                }
            }
        }
    }
    return nullptr;
}

} // namespace

extern "C" {

// region UUID

void ble_uuid_from_16(uint16_t value, BleUuid* out_uuid) {
    memcpy(out_uuid->bytes, BASE_UUID, sizeof(BASE_UUID));
    out_uuid->bytes[SHORT_UUID_OFFSET] = static_cast<uint8_t>(value & 0xFF);
    out_uuid->bytes[SHORT_UUID_OFFSET + 1] = static_cast<uint8_t>(value >> 8);
}

bool ble_uuid_parse(const char* text, BleUuid* out_uuid) {
    const size_t length = strlen(text);
    if (length == 4) {
        uint8_t value[2];
        if (!parse_hex(text, value, sizeof(value))) {
            return false;
        }
        ble_uuid_from_16(static_cast<uint16_t>((value[0] << 8) | value[1]), out_uuid);
        return true;
    }
    if (length != BLE_UUID_STRING_LENGTH) {
        return false;
    }
    uint8_t big_endian[16];
    if (!parse_hex(text, big_endian, sizeof(big_endian))) {
        return false;
    }
    for (size_t i = 0; i < 16; i++) {
        out_uuid->bytes[i] = big_endian[15 - i];
    }
    return true;
}

bool ble_uuid_to_16(const BleUuid* uuid, uint16_t* out_value) {
    if (memcmp(uuid->bytes, BASE_UUID, SHORT_UUID_OFFSET) != 0 || uuid->bytes[14] != 0 || uuid->bytes[15] != 0) {
        return false;
    }
    *out_value = static_cast<uint16_t>(uuid->bytes[SHORT_UUID_OFFSET] | (uuid->bytes[SHORT_UUID_OFFSET + 1] << 8));
    return true;
}

bool ble_uuid_equals(const BleUuid* a, const BleUuid* b) {
    return memcmp(a->bytes, b->bytes, sizeof(a->bytes)) == 0;
}

void ble_uuid_to_string(const BleUuid* uuid, char* out) {
    uint16_t short_uuid;
    if (ble_uuid_to_16(uuid, &short_uuid)) {
        snprintf(out, BLE_UUID_STRING_LENGTH + 1, "%04x", short_uuid);
        return;
    }
    const uint8_t* b = uuid->bytes;
    snprintf(out, BLE_UUID_STRING_LENGTH + 1,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[15], b[14], b[13], b[12], b[11], b[10], b[9], b[8],
        b[7], b[6], b[5], b[4], b[3], b[2], b[1], b[0]);
}

// endregion

// region Transport functions

const DeviceType BLE_PEER_TYPE {
    .name = "ble_peer",
};

bool ble_peer_is_supported(const BleUuid* services, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (find_driver_for_service(services[i]) != nullptr) {
            return true;
        }
    }
    return false;
}

error_t ble_peer_add_start(Device* device, Device* parent) {
    Driver* driver = find_driver(*get_config(device));
    if (driver == nullptr) {
        LOG_I(TAG, "No driver for %s", device->name);
        return ERROR_NOT_FOUND;
    }

    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_parent(device, parent);
    device_set_driver(device, driver);
    error = device_add(device);
    if (error != ERROR_NONE) {
        device_destruct(device);
        return error;
    }
    error = device_start(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to start %s with %s: %s", device->name, driver->name, error_to_string(error));
        device_remove(device);
        device_destruct(device);
        return error;
    }
    LOG_I(TAG, "%s bound to %s", device->name, driver->name);
    return ERROR_NONE;
}

error_t ble_peer_stop_remove(Device* device) {
    error_t error = device_stop(device);
    if (error == ERROR_NONE) {
        error = device_remove(device);
    }
    if (error == ERROR_NONE) {
        error = device_destruct(device);
    }
    return error;
}

void ble_peer_notify(Device* device, uint16_t handle, const uint8_t* data, size_t length) {
    if (!device_is_ready(device)) {
        return;
    }
    const auto* api = static_cast<const BlePeerDriverApi*>(device_get_driver(device)->api);
    if (api != nullptr && api->on_notify != nullptr) {
        api->on_notify(device, handle, data, length);
    }
}

// endregion

// region Driver functions

error_t ble_peer_get_address(Device* device, BtAddr out_addr) {
    memcpy(out_addr, get_config(device)->addr, BT_ADDR_LEN);
    return ERROR_NONE;
}

const char* ble_peer_get_name(Device* device) {
    const char* name = get_config(device)->name;
    return name != nullptr ? name : "";
}

const BleGattService* ble_peer_get_services(Device* device, size_t* out_count) {
    const auto* config = get_config(device);
    *out_count = config->service_count;
    return config->services;
}

const BleGattService* ble_peer_find_service(Device* device, const BleUuid* uuid) {
    const auto* config = get_config(device);
    for (size_t i = 0; i < config->service_count; i++) {
        if (ble_uuid_equals(&config->services[i].uuid, uuid)) {
            return &config->services[i];
        }
    }
    return nullptr;
}

const BleGattCharacteristic* ble_gatt_service_find_characteristic(const BleGattService* service, const BleUuid* uuid) {
    for (size_t i = 0; i < service->characteristic_count; i++) {
        if (ble_uuid_equals(&service->characteristics[i].uuid, uuid)) {
            return &service->characteristics[i];
        }
    }
    return nullptr;
}

const BleGattDescriptor* ble_gatt_characteristic_find_descriptor(const BleGattCharacteristic* characteristic, const BleUuid* uuid) {
    for (size_t i = 0; i < characteristic->descriptor_count; i++) {
        if (ble_uuid_equals(&characteristic->descriptors[i].uuid, uuid)) {
            return &characteristic->descriptors[i];
        }
    }
    return nullptr;
}

error_t ble_peer_read(Device* device, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t timeout) {
    const auto* config = get_config(device);
    return config->transport->read(config->transport_context, handle, data, capacity, out_length, timeout);
}

error_t ble_peer_write(Device* device, uint16_t handle, const uint8_t* data, size_t length, bool with_response, TickType_t timeout) {
    const auto* config = get_config(device);
    return config->transport->write(config->transport_context, handle, data, length, with_response, timeout);
}

error_t ble_peer_set_notify(Device* device, uint16_t handle, bool enabled, TickType_t timeout) {
    const auto* config = get_config(device);
    return config->transport->set_notify(config->transport_context, handle, enabled, timeout);
}

uint16_t ble_peer_get_mtu(Device* device) {
    const auto* config = get_config(device);
    return config->transport->get_mtu(config->transport_context);
}

error_t ble_peer_disconnect(Device* device) {
    const auto* config = get_config(device);
    return config->transport->disconnect(config->transport_context);
}

bool ble_peer_is_connected(Device* device) {
    const auto* config = get_config(device);
    return config->transport->is_connected(config->transport_context);
}

error_t ble_peer_get_rssi(Device* device, int8_t* out_rssi) {
    const auto* config = get_config(device);
    if (config->transport->get_rssi == nullptr) return ERROR_NOT_SUPPORTED;
    return config->transport->get_rssi(config->transport_context, out_rssi);
}

error_t ble_peer_set_connection_params(Device* device, const BleConnectionParams* params) {
    const auto* config = get_config(device);
    if (config->transport->set_connection_params == nullptr) return ERROR_NOT_SUPPORTED;
    if (params->interval_min < 6 || params->interval_max > 3200 || params->interval_min > params->interval_max ||
        params->latency > 499 || params->supervision_timeout < 10 || params->supervision_timeout > 3200) {
        return ERROR_INVALID_ARGUMENT;
    }
    return config->transport->set_connection_params(config->transport_context, params);
}

error_t ble_peer_set_phy(Device* device, uint8_t phy_mask) {
    const auto* config = get_config(device);
    if (config->transport->set_phy == nullptr) return ERROR_NOT_SUPPORTED;
    if (phy_mask == 0 || (phy_mask & ~(BLE_PHY_1M | BLE_PHY_2M | BLE_PHY_CODED)) != 0) return ERROR_INVALID_ARGUMENT;
    return config->transport->set_phy(config->transport_context, phy_mask);
}

error_t ble_peer_set_data_length(Device* device, uint16_t tx_octets) {
    const auto* config = get_config(device);
    if (config->transport->set_data_length == nullptr) return ERROR_NOT_SUPPORTED;
    if (tx_octets < 27 || tx_octets > 251) return ERROR_INVALID_ARGUMENT;
    return config->transport->set_data_length(config->transport_context, tx_octets);
}

// endregion

} // extern "C"
