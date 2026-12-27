// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/ble_peer.h>
#include <tactility/freertos/semphr.h>
#include <tactility/std/vector.hpp>

#include <atomic>

/**
 * The GATT client of a central connection: discovery, the blocking procedures with their
 * timeouts and the retry after securing the link. The Bluetooth stack is behind GattClientApi,
 * so this runs without one in the tests.
 */

constexpr uint16_t GATT_CONN_NONE = 0xFFFF;

enum class GattStatus {
    Ok,
    Timeout,
    NotConnected,
    NoMemory,
    /** The peer requires an authenticated or encrypted link */
    InsufficientSecurity,
    NotPermitted,
    NotFound,
    Busy,
    Failed,
};

struct GattFoundService {
    BleUuid uuid;
    uint16_t start;
    uint16_t end;
};

struct GattFoundCharacteristic {
    BleUuid uuid;
    uint16_t definition;
    uint16_t value;
    uint8_t properties;
};

/**
 * A procedure that a task waits for. The waiting task and the stack both hold a reference, so a
 * task that stops waiting at a timeout doesn't free it under a late completion.
 */
struct GattOp {
    std::atomic<int> references {2};
    SemaphoreHandle_t done = nullptr;
    GattStatus status = GattStatus::Ok;
    uint16_t mtu = 0;
    tt::std::vector<uint8_t> value;
    tt::std::vector<GattFoundService> services;
    tt::std::vector<GattFoundCharacteristic> characteristics;
    tt::std::vector<BleGattDescriptor> descriptors;
};

/** The longest attribute value */
constexpr size_t GATT_MAX_ATTRIBUTE_SIZE = 512;

constexpr size_t GATT_DATABASE_HASH_SIZE = 16;

constexpr uint16_t GATT_UUID_SERVICE_CHANGED = 0x2A05;

/** For the stack: completes the procedure and drops the reference of the stack */
void gatt_op_finish(GattOp* op, GattStatus status);

/**
 * The GATT procedures of a Bluetooth stack. A procedure that returns Ok has started and is
 * completed later with gatt_op_finish(). The results are added to the GattOp.
 */
struct GattClientApi {
    /** Sets GattOp::mtu */
    GattStatus (*exchange_mtu)(uint16_t conn, GattOp* op);
    /** Adds the primary services to GattOp::services */
    GattStatus (*discover_services)(uint16_t conn, GattOp* op);
    /** Adds the characteristics in the handle range to GattOp::characteristics */
    GattStatus (*discover_characteristics)(uint16_t conn, uint16_t start, uint16_t end, GattOp* op);
    /** Adds the descriptors of a characteristic, from after its value handle up to end, to GattOp::descriptors */
    GattStatus (*discover_descriptors)(uint16_t conn, uint16_t value_handle, uint16_t end, GattOp* op);
    /** Reads the whole value into GattOp::value */
    GattStatus (*read)(uint16_t conn, uint16_t handle, GattOp* op);
    /** Reads the value of the first attribute with the 16-bit UUID into GattOp::value */
    GattStatus (*read_by_uuid16)(uint16_t conn, uint16_t uuid, GattOp* op);
    /** Writes a value of any length with response. Without op nobody waits for the response. */
    GattStatus (*write)(uint16_t conn, uint16_t handle, const uint8_t* data, size_t length, GattOp* op);
    GattStatus (*write_no_response)(uint16_t conn, uint16_t handle, const uint8_t* data, size_t length);
    /** Pairs, or encrypts with the bond. GattClient::encrypted is set when that succeeded. */
    GattStatus (*initiate_security)(uint16_t conn);
    /** 0 when unknown */
    uint16_t (*get_mtu)(uint16_t conn);
    GattStatus (*terminate)(uint16_t conn);
    GattStatus (*get_rssi)(uint16_t conn, int8_t* out_rssi);
    GattStatus (*set_connection_params)(uint16_t conn, const BleConnectionParams* params);
    GattStatus (*set_phy)(uint16_t conn, uint8_t phy_mask);
    GattStatus (*set_data_length)(uint16_t conn, uint16_t tx_octets);
};

struct GattClient {
    const GattClientApi* api = nullptr;
    std::atomic<uint16_t> connHandle {GATT_CONN_NONE};
    std::atomic<bool> connected {false};
    std::atomic<bool> encrypted {false};
    // Set by the stack when pairing or encrypting failed
    std::atomic<bool> securityFailed {false};
    // The user may have to confirm a passkey. The stack ends a pairing that stalls for 30 seconds.
    TickType_t securityTimeout = pdMS_TO_TICKS(60000);
    // Some peripherals reject requests right after the link was encrypted
    TickType_t encryptedSettleTime = pdMS_TO_TICKS(500);
    // The GATT database. The services point into the characteristics, and those into the descriptors.
    tt::std::vector<BleGattService> services;
    tt::std::vector<BleGattCharacteristic> characteristics;
    tt::std::vector<BleGattDescriptor> descriptors;
    // The Database Hash (0x2B2A) of the database, when the peer has one
    bool hasDatabaseHash = false;
    uint8_t databaseHash[GATT_DATABASE_HASH_SIZE] = {};
};

/** Discovers the primary services with their characteristics and descriptors */
GattStatus gatt_client_discover(GattClient* client, TickType_t timeout);

/**
 * Takes the database from the cache when it's still valid, or discovers it.
 * The cache is valid when the peer's Database Hash equals the cached one, or when neither has
 * one and the peer is bonded, as a bonded peer indicates Service Changed instead.
 * A read of the hash that fails without telling whether the peer has one makes the cache invalid.
 * @param[in] cache the data of gatt_client_save_database(), or nullptr
 * @param[out] out_from_cache whether the cached database is used
 */
GattStatus gatt_client_restore_or_discover(GattClient* client, const tt::std::vector<uint8_t>* cache, bool bonded, TickType_t timeout, bool* out_from_cache);

/** Serializes the database with its hash */
tt::std::vector<uint8_t> gatt_client_save_database(const GattClient* client);

/**
 * Restores the database and its hash from the data of gatt_client_save_database()
 * @return false when the data isn't valid, which leaves the database empty
 */
bool gatt_client_load_database(GattClient* client, const uint8_t* data, size_t length);

/** @return the value handle of the first characteristic with the 16-bit UUID, or 0 */
uint16_t gatt_client_find_characteristic(const GattClient* client, uint16_t uuid);

/** Enables the indications of Service Changed, when the peer has it */
void gatt_client_subscribe_service_changed(GattClient* client, TickType_t timeout);

/**
 * Pairs, or encrypts the link with the bond, and waits until it's encrypted.
 * @return false when the link isn't encrypted
 */
bool gatt_client_secure(GattClient* client);

/** Exchanges the MTU, the result is ignored */
void gatt_client_exchange_mtu(GattClient* client, TickType_t timeout);

error_t gatt_status_to_error(GattStatus status);

/** The transport of a BLE peer device, with a GattClient as context */
extern const BlePeerTransportApi GATT_CLIENT_TRANSPORT;
