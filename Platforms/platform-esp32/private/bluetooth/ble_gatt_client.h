// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/ble_peer.h>
#include <tactility/freertos/semphr.h>

#include <atomic>
#include <vector>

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
    std::vector<uint8_t> value;
    std::vector<GattFoundService> services;
    std::vector<GattFoundCharacteristic> characteristics;
    std::vector<BleGattDescriptor> descriptors;
};

/** The longest attribute value */
constexpr size_t GATT_MAX_ATTRIBUTE_SIZE = 512;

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
    TickType_t securityTimeout = pdMS_TO_TICKS(15000);
    // Some peripherals reject requests right after the link was encrypted
    TickType_t encryptedSettleTime = pdMS_TO_TICKS(500);
    // The GATT database. The services point into the characteristics, and those into the descriptors.
    std::vector<BleGattService> services;
    std::vector<BleGattCharacteristic> characteristics;
    std::vector<BleGattDescriptor> descriptors;
};

/** Discovers the primary services with their characteristics and descriptors */
GattStatus gatt_client_discover(GattClient* client, TickType_t timeout);

/** Exchanges the MTU, the result is ignored */
void gatt_client_exchange_mtu(GattClient* client, TickType_t timeout);

error_t gatt_status_to_error(GattStatus status);

/** The transport of a BLE peer device, with a GattClient as context */
extern const BlePeerTransportApi GATT_CLIENT_TRANSPORT;
