// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/drivers/bluetooth.h>
#include <tactility/error.h>
#include <tactility/freertos/freertos.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct DeviceType;

// region UUID

/** Length of the longest string of ble_uuid_to_string(), without the NUL terminator */
#define BLE_UUID_STRING_LENGTH 36

/** A UUID of the Bluetooth base UUID, such as 0x180D for the Heart Rate service */
void ble_uuid_from_16(uint16_t value, struct BleUuid* out_uuid);

/**
 * @param[in] text "180d", "0000180d-0000-1000-8000-00805f9b34fb" or another 128-bit UUID with dashes, in any case
 * @return false when the text is not a UUID
 */
bool ble_uuid_parse(const char* text, struct BleUuid* out_uuid);

/** @return true when the UUID is a 16-bit UUID of the Bluetooth base UUID, which is then written to out_value */
bool ble_uuid_to_16(const struct BleUuid* uuid, uint16_t* out_value);

bool ble_uuid_equals(const struct BleUuid* a, const struct BleUuid* b);

/**
 * Writes "180d" for a 16-bit UUID of the Bluetooth base UUID, else the 128-bit UUID in lower case with dashes.
 * @param[out] out at least BLE_UUID_STRING_LENGTH + 1 bytes
 */
void ble_uuid_to_string(const struct BleUuid* uuid, char* out);

// endregion

// region GATT database

#define BLE_GATT_PROPERTY_BROADCAST 0x01
#define BLE_GATT_PROPERTY_READ 0x02
#define BLE_GATT_PROPERTY_WRITE_NO_RESPONSE 0x04
#define BLE_GATT_PROPERTY_WRITE 0x08
#define BLE_GATT_PROPERTY_NOTIFY 0x10
#define BLE_GATT_PROPERTY_INDICATE 0x20

/**
 * Attribute handles identify a characteristic or descriptor on one connection.
 * They're the ATT handles on most transports, but drivers must not assume that.
 */
struct BleGattDescriptor {
    struct BleUuid uuid;
    uint16_t handle;
};

struct BleGattCharacteristic {
    struct BleUuid uuid;
    /** The handle of the value */
    uint16_t handle;
    /** BLE_GATT_PROPERTY_* flags */
    uint8_t properties;
    const struct BleGattDescriptor* descriptors;
    size_t descriptor_count;
};

struct BleGattService {
    struct BleUuid uuid;
    const struct BleGattCharacteristic* characteristics;
    size_t characteristic_count;
};

// endregion

// region Peer devices

/** Connection parameters, see the Bluetooth Core Specification for the ranges */
struct BleConnectionParams {
    /** The shortest connection interval, in units of 1.25 ms (6 to 3200) */
    uint16_t interval_min;
    /** The longest connection interval, in units of 1.25 ms (6 to 3200) */
    uint16_t interval_max;
    /** The number of connection events the peripheral may skip (0 to 499) */
    uint16_t latency;
    /** The supervision timeout, in units of 10 ms (10 to 3200) */
    uint16_t supervision_timeout;
};

/** PHY flags for ble_peer_set_phy() */
#define BLE_PHY_1M 0x01
#define BLE_PHY_2M 0x02
#define BLE_PHY_CODED 0x04

/**
 * Operations of the transport that created the peer device.
 * The blocking operations run on the task of the caller, never on the task of the transport.
 */
struct BlePeerTransportApi {
    error_t (*read)(void* context, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t timeout);
    /** Doesn't wait for the response when timeout is 0, and must then work on the task of the transport */
    error_t (*write)(void* context, uint16_t handle, const uint8_t* data, size_t length, bool with_response, TickType_t timeout);
    /** Enables or disables the notifications of a characteristic, or its indications when it can't notify */
    error_t (*set_notify)(void* context, uint16_t handle, bool enabled, TickType_t timeout);
    uint16_t (*get_mtu)(void* context);
    error_t (*disconnect)(void* context);
    bool (*is_connected)(void* context);
    /** NULL when not supported */
    error_t (*get_rssi)(void* context, int8_t* out_rssi);
    /** NULL when not supported */
    error_t (*set_connection_params)(void* context, const struct BleConnectionParams* params);
    /** NULL when not supported */
    error_t (*set_phy)(void* context, uint8_t phy_mask);
    /** NULL when not supported */
    error_t (*set_data_length)(void* context, uint16_t tx_octets);
};

/** The config of a peer device. It doesn't change while the device exists, and the memory it points to stays valid until the device is released. */
struct BlePeerConfig {
    BtAddr addr;
    /** The name of the peer, empty when it's unknown */
    const char* name;
    /** The primary services, in the order of their handles */
    const struct BleGattService* services;
    size_t service_count;
    const struct BlePeerTransportApi* transport;
    void* transport_context;
};

/** The api of a driver for peer devices */
struct BlePeerDriverApi {
    /**
     * A notification or indication of a characteristic that the driver enabled with ble_peer_set_notify().
     * Runs on the task of the transport: don't block, and don't call the blocking ble_peer functions.
     */
    void (*on_notify)(struct Device* device, uint16_t handle, const uint8_t* data, size_t length);
};

/** A peripheral that is connected to this device as central */
extern const struct DeviceType BLE_PEER_TYPE;

/** The compatible string prefix of drivers for the peers that have a primary service, followed by ble_uuid_to_string() */
#define BLE_PEER_COMPATIBLE_SERVICE_PREFIX "ble,svc:"

// region Transport functions

/**
 * Adds and starts a peer device with the driver for its services.
 * The driver is the one of the first service in this order: the 128-bit services, then the
 * 16-bit ones, then services that peers have next to their main one (Battery), each in the
 * order of their handles.
 * The device comes from device_create() with a BlePeerConfig as config. The transport frees the memory that the
 * config points to in the release function of the device (device_set_release()), and removes the device with
 * device_destroy(), also when this fails.
 * @retval ERROR_NOT_FOUND when no driver supports the peer
 */
error_t ble_peer_add_start(struct Device* device);

/**
 * @return true when a driver supports one of these services, e.g. the ones a peer advertises.
 * A peer can have more services than it advertises.
 */
bool ble_peer_is_supported(const struct BleUuid* services, size_t count);

/** Passes a notification or indication to the driver of a ready device */
void ble_peer_notify(struct Device* device, uint16_t handle, const uint8_t* data, size_t length);

// endregion

// region Driver functions

error_t ble_peer_get_address(struct Device* device, BtAddr out_addr);

/** @return the name of the peer, empty when it's unknown */
const char* ble_peer_get_name(struct Device* device);

/** @return the primary services of the peer, which stay valid while the device exists */
const struct BleGattService* ble_peer_get_services(struct Device* device, size_t* out_count);

/** @return the first primary service with the UUID, or NULL */
const struct BleGattService* ble_peer_find_service(struct Device* device, const struct BleUuid* uuid);

/** @return the first characteristic of the service with the UUID, or NULL */
const struct BleGattCharacteristic* ble_gatt_service_find_characteristic(const struct BleGattService* service, const struct BleUuid* uuid);

/** @return the first descriptor of the characteristic with the UUID, or NULL */
const struct BleGattDescriptor* ble_gatt_characteristic_find_descriptor(const struct BleGattCharacteristic* characteristic, const struct BleUuid* uuid);

/**
 * Reads the value of a characteristic or descriptor, also when it's longer than the MTU.
 * Blocks: don't call it from on_notify().
 * @param[out] out_length the length of the value. A longer value is cut to capacity.
 */
error_t ble_peer_read(struct Device* device, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t timeout);

/**
 * Writes the value of a characteristic or descriptor.
 * Blocks until the peer responded, or until the write was queued when with_response is false.
 * With a timeout of 0 it doesn't wait for the response: on_notify() can call it then.
 */
error_t ble_peer_write(struct Device* device, uint16_t handle, const uint8_t* data, size_t length, bool with_response, TickType_t timeout);

/** Enables or disables the notifications of a characteristic, or its indications when it can't notify. Blocks. */
error_t ble_peer_set_notify(struct Device* device, uint16_t handle, bool enabled, TickType_t timeout);

/** @return the ATT MTU of the connection. A write without response carries at most MTU - 3 bytes. */
uint16_t ble_peer_get_mtu(struct Device* device);

/** Disconnects the peer. The device stops and is removed afterwards. */
error_t ble_peer_disconnect(struct Device* device);

/** @return false once the link is gone, before the device is stopped */
bool ble_peer_is_connected(struct Device* device);

/**
 * Reads the signal strength of the link.
 * @retval ERROR_NOT_SUPPORTED the transport can't read it
 */
error_t ble_peer_get_rssi(struct Device* device, int8_t* out_rssi);

/**
 * Requests other connection parameters, e.g. a short interval for low latency or a long one to
 * save power. The peer may reject them. Doesn't wait for the update.
 * @retval ERROR_NOT_SUPPORTED the transport can't change them
 */
error_t ble_peer_set_connection_params(struct Device* device, const struct BleConnectionParams* params);

/**
 * Requests the PHYs to use in both directions, as BLE_PHY_* flags. Doesn't wait for the update.
 * @retval ERROR_NOT_SUPPORTED the transport can't change them
 */
error_t ble_peer_set_phy(struct Device* device, uint8_t phy_mask);

/**
 * Requests the longest packet payload to send (27 to 251 bytes), so long writes and notifications
 * take fewer packets. Doesn't wait for the update.
 * @retval ERROR_NOT_SUPPORTED the transport can't change it
 */
error_t ble_peer_set_data_length(struct Device* device, uint16_t tx_octets);

// endregion

// endregion

#ifdef __cplusplus
}
#endif
