// SPDX-License-Identifier: Apache-2.0
#include <bluetooth/ble_gatt_client.h>

#include <tactility/Memory.hpp>
#include <tactility/freertos/task.h>
#include <tactility/log.h>

#include <algorithm>
#include <cstring>

constexpr auto* TAG = "ble_gatt_client";

constexpr TickType_t SECURITY_POLL_INTERVAL = pdMS_TO_TICKS(50);
constexpr uint16_t DEFAULT_MTU = 23;
constexpr uint16_t ATT_WRITE_HEADER_SIZE = 3;
constexpr uint16_t UUID_CCCD = 0x2902;
constexpr uint16_t CCCD_NOTIFY = 0x0001;
constexpr uint16_t CCCD_INDICATE = 0x0002;
constexpr uint16_t UUID_DATABASE_HASH = 0x2B2A;
constexpr uint8_t DATABASE_FORMAT_VERSION = 1;
// The sizes that gatt_client_save_database() writes
constexpr size_t DATABASE_HEADER_SIZE = 2 + GATT_DATABASE_HASH_SIZE + 3 * 2;
constexpr size_t DATABASE_SERVICE_SIZE = sizeof(BleUuid) + 2;
constexpr size_t DATABASE_CHARACTERISTIC_SIZE = sizeof(BleUuid) + 2 + 1 + 2;
constexpr size_t DATABASE_DESCRIPTOR_SIZE = sizeof(BleUuid) + 2;

// region Procedures

static GattOp* allocOp() {
    auto* op = tt::newObject<GattOp>();
    if (op != nullptr) {
        op->done = xSemaphoreCreateBinary();
        if (op->done == nullptr) {
            tt::deleteObject(op);
            return nullptr;
        }
    }
    return op;
}

static void releaseOp(GattOp* op) {
    if (op->references.fetch_sub(1) == 1) {
        vSemaphoreDelete(op->done);
        tt::deleteObject(op);
    }
}

void gatt_op_finish(GattOp* op, GattStatus status) {
    op->status = status;
    xSemaphoreGive(op->done);
    releaseOp(op);
}

/**
 * Starts a procedure with start(op) and waits for it.
 * @param[out] out the finished procedure, which the caller releases. Only set when it succeeded.
 */
template <typename Start>
static GattStatus runOp(Start start, TickType_t timeout, GattOp** out) {
    GattOp* op = allocOp();
    if (op == nullptr) {
        return GattStatus::NoMemory;
    }
    const GattStatus started = start(op);
    if (started != GattStatus::Ok) {
        releaseOp(op);
        releaseOp(op);
        return started;
    }
    if (xSemaphoreTake(op->done, timeout) != pdTRUE) {
        releaseOp(op);
        return GattStatus::Timeout;
    }
    const GattStatus status = op->status;
    if (status == GattStatus::Ok && out != nullptr) {
        *out = op;
    } else {
        releaseOp(op);
    }
    return status;
}

/**
 * Pairs or encrypts the link, and waits until it's encrypted.
 * @param wasEncrypted whether the link was encrypted when the failed procedure started
 */
static bool secureLink(GattClient* client, bool wasEncrypted) {
    if (client->encrypted.load()) {
        // Encrypted while the procedure failed
        if (wasEncrypted) {
            return false;
        }
        vTaskDelay(client->encryptedSettleTime);
        return client->connected.load();
    }
    client->securityFailed.store(false);
    const GattStatus status = client->api->initiate_security(client->connHandle.load());
    if (status != GattStatus::Ok && status != GattStatus::Busy) {
        LOG_W(TAG, "Security initiation failed");
        return false;
    }
    const TickType_t start = xTaskGetTickCount();
    while (!client->encrypted.load() && !client->securityFailed.load() && client->connected.load() && xTaskGetTickCount() - start < client->securityTimeout) {
        vTaskDelay(SECURITY_POLL_INTERVAL);
    }
    if (!client->encrypted.load()) {
        return false;
    }
    vTaskDelay(client->encryptedSettleTime);
    return client->connected.load();
}

bool gatt_client_secure(GattClient* client) {
    return secureLink(client, false);
}

/** Runs a procedure, and once more after securing the link when the peer requires it */
template <typename Start>
static GattStatus runSecuredOp(GattClient* client, Start start, TickType_t timeout, GattOp** out) {
    const bool wasEncrypted = client->encrypted.load();
    GattStatus status = runOp(start, timeout, out);
    if (status == GattStatus::InsufficientSecurity && secureLink(client, wasEncrypted)) {
        status = runOp(start, timeout, out);
    }
    return status;
}

error_t gatt_status_to_error(GattStatus status) {
    switch (status) {
        case GattStatus::Ok:
            return ERROR_NONE;
        case GattStatus::Timeout:
            return ERROR_TIMEOUT;
        case GattStatus::NotConnected:
            return ERROR_INVALID_STATE;
        case GattStatus::NoMemory:
            return ERROR_OUT_OF_MEMORY;
        case GattStatus::InsufficientSecurity:
        case GattStatus::NotPermitted:
            return ERROR_NOT_ALLOWED;
        case GattStatus::NotFound:
            return ERROR_NOT_FOUND;
        case GattStatus::Busy:
            return ERROR_RESOURCE_BUSY;
        default:
            return ERROR_RESOURCE;
    }
}

// endregion

// region Discovery

void gatt_client_exchange_mtu(GattClient* client, TickType_t timeout) {
    const uint16_t conn = client->connHandle.load();
    runOp([client, conn](GattOp* op) { return client->api->exchange_mtu(conn, op); }, timeout, nullptr);
}

GattStatus gatt_client_discover(GattClient* client, TickType_t timeout) {
    const uint16_t conn = client->connHandle.load();
    const GattClientApi* api = client->api;
    GattOp* services_op = nullptr;
    GattStatus status = runSecuredOp(client, [api, conn](GattOp* op) {
        return api->discover_services(conn, op);
    }, timeout, &services_op);
    if (status != GattStatus::Ok) {
        LOG_W(TAG, "Service discovery failed");
        return status;
    }
    const tt::std::vector<GattFoundService> found_services = services_op->services;
    releaseOp(services_op);

    // Discovered first, as the pointers between the vectors are only set when their sizes are final
    tt::std::vector<tt::std::vector<GattFoundCharacteristic>> service_characteristics;
    tt::std::vector<tt::std::vector<BleGattDescriptor>> characteristic_descriptors;
    for (const auto& service : found_services) {
        GattOp* op = nullptr;
        status = runSecuredOp(client, [api, conn, &service](GattOp* op) {
            return api->discover_characteristics(conn, service.start, service.end, op);
        }, timeout, &op);
        if (status != GattStatus::Ok) {
            LOG_W(TAG, "Characteristic discovery failed");
            return status;
        }
        auto characteristics = op->characteristics;
        releaseOp(op);
        std::sort(characteristics.begin(), characteristics.end(), [](const GattFoundCharacteristic& a, const GattFoundCharacteristic& b) {
            return a.definition < b.definition;
        });

        for (size_t i = 0; i < characteristics.size(); i++) {
            const uint16_t value = characteristics[i].value;
            const uint16_t end = i + 1 < characteristics.size() ? characteristics[i + 1].definition - 1 : service.end;
            tt::std::vector<BleGattDescriptor> descriptors;
            if (end > value) {
                GattOp* descriptor_op = nullptr;
                status = runSecuredOp(client, [api, conn, value, end](GattOp* op) {
                    return api->discover_descriptors(conn, value, end, op);
                }, timeout, &descriptor_op);
                if (status != GattStatus::Ok) {
                    LOG_W(TAG, "Descriptor discovery failed");
                    return status;
                }
                descriptors = descriptor_op->descriptors;
                releaseOp(descriptor_op);
            }
            characteristic_descriptors.push_back(std::move(descriptors));
        }
        service_characteristics.push_back(std::move(characteristics));
    }

    size_t descriptor_count = 0;
    for (const auto& descriptors : characteristic_descriptors) {
        descriptor_count += descriptors.size();
    }
    client->services.clear();
    client->characteristics.clear();
    client->descriptors.clear();
    client->services.reserve(found_services.size());
    client->characteristics.reserve(characteristic_descriptors.size());
    client->descriptors.reserve(descriptor_count);

    size_t characteristic_index = 0;
    for (size_t s = 0; s < found_services.size(); s++) {
        BleGattService service = {};
        service.uuid = found_services[s].uuid;
        service.characteristics = client->characteristics.data() + client->characteristics.size();
        service.characteristic_count = service_characteristics[s].size();
        for (const auto& found : service_characteristics[s]) {
            const auto& descriptors = characteristic_descriptors[characteristic_index++];
            BleGattCharacteristic characteristic = {};
            characteristic.uuid = found.uuid;
            characteristic.handle = found.value;
            characteristic.properties = found.properties;
            characteristic.descriptors = client->descriptors.data() + client->descriptors.size();
            characteristic.descriptor_count = descriptors.size();
            client->descriptors.insert(client->descriptors.end(), descriptors.begin(), descriptors.end());
            client->characteristics.push_back(characteristic);
        }
        client->services.push_back(service);
    }
    return GattStatus::Ok;
}

// endregion

// region Transport

static error_t transportRead(void* context, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t timeout) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    const uint16_t conn = client->connHandle.load();
    const GattClientApi* api = client->api;
    GattOp* op = nullptr;
    const GattStatus status = runSecuredOp(client, [api, conn, handle](GattOp* op) {
        return api->read(conn, handle, op);
    }, timeout, &op);
    if (status != GattStatus::Ok) {
        return gatt_status_to_error(status);
    }
    *out_length = op->value.size();
    memcpy(data, op->value.data(), std::min(capacity, op->value.size()));
    releaseOp(op);
    return ERROR_NONE;
}

static uint16_t transportGetMtu(void* context) {
    auto* client = static_cast<GattClient*>(context);
    const uint16_t mtu = client->connected.load() ? client->api->get_mtu(client->connHandle.load()) : 0;
    return mtu != 0 ? mtu : DEFAULT_MTU;
}

static error_t transportWrite(void* context, uint16_t handle, const uint8_t* data, size_t length, bool with_response, TickType_t timeout) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    if (length > GATT_MAX_ATTRIBUTE_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    const uint16_t conn = client->connHandle.load();
    const GattClientApi* api = client->api;
    if (!with_response) {
        if (length > transportGetMtu(client) - ATT_WRITE_HEADER_SIZE) {
            return ERROR_INVALID_ARGUMENT;
        }
        return gatt_status_to_error(api->write_no_response(conn, handle, data, length));
    }
    if (timeout == 0) {
        return gatt_status_to_error(api->write(conn, handle, data, length, nullptr));
    }
    return gatt_status_to_error(runSecuredOp(client, [api, conn, handle, data, length](GattOp* op) {
        return api->write(conn, handle, data, length, op);
    }, timeout, nullptr));
}

static error_t transportSetNotify(void* context, uint16_t handle, bool enabled, TickType_t timeout) {
    auto* client = static_cast<GattClient*>(context);
    auto characteristic = std::find_if(client->characteristics.begin(), client->characteristics.end(), [handle](const BleGattCharacteristic& c) {
        return c.handle == handle;
    });
    if (characteristic == client->characteristics.end()) {
        return ERROR_NOT_FOUND;
    }
    BleUuid cccd_uuid;
    ble_uuid_from_16(UUID_CCCD, &cccd_uuid);
    const BleGattDescriptor* cccd = ble_gatt_characteristic_find_descriptor(&*characteristic, &cccd_uuid);
    if (cccd == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    uint16_t value = 0;
    if (enabled) {
        if ((characteristic->properties & BLE_GATT_PROPERTY_NOTIFY) != 0) {
            value = CCCD_NOTIFY;
        } else if ((characteristic->properties & BLE_GATT_PROPERTY_INDICATE) != 0) {
            value = CCCD_INDICATE;
        } else {
            return ERROR_NOT_SUPPORTED;
        }
    }
    const uint8_t data[2] = { static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8) };
    return transportWrite(client, cccd->handle, data, sizeof(data), true, timeout);
}

static error_t transportDisconnect(void* context) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    return gatt_status_to_error(client->api->terminate(client->connHandle.load()));
}

static bool transportIsConnected(void* context) {
    return static_cast<GattClient*>(context)->connected.load();
}

static error_t transportGetRssi(void* context, int8_t* out_rssi) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    return gatt_status_to_error(client->api->get_rssi(client->connHandle.load(), out_rssi));
}

static error_t transportSetConnectionParams(void* context, const BleConnectionParams* params) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    return gatt_status_to_error(client->api->set_connection_params(client->connHandle.load(), params));
}

static error_t transportSetPhy(void* context, uint8_t phy_mask) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    return gatt_status_to_error(client->api->set_phy(client->connHandle.load(), phy_mask));
}

static error_t transportSetDataLength(void* context, uint16_t tx_octets) {
    auto* client = static_cast<GattClient*>(context);
    if (!client->connected.load()) {
        return ERROR_INVALID_STATE;
    }
    return gatt_status_to_error(client->api->set_data_length(client->connHandle.load(), tx_octets));
}

const BlePeerTransportApi GATT_CLIENT_TRANSPORT = {
    .read = transportRead,
    .write = transportWrite,
    .set_notify = transportSetNotify,
    .get_mtu = transportGetMtu,
    .disconnect = transportDisconnect,
    .is_connected = transportIsConnected,
    .get_rssi = transportGetRssi,
    .set_connection_params = transportSetConnectionParams,
    .set_phy = transportSetPhy,
    .set_data_length = transportSetDataLength,
};

// endregion

// region Cache

namespace {

class Writer {
public:
    tt::std::vector<uint8_t> data;

    void u8(uint8_t value) { data.push_back(value); }
    void u16(uint16_t value) {
        data.push_back(static_cast<uint8_t>(value));
        data.push_back(static_cast<uint8_t>(value >> 8));
    }
    void bytes(const uint8_t* value, size_t length) { data.insert(data.end(), value, value + length); }
    void uuid(const BleUuid& value) { bytes(value.bytes, sizeof(value.bytes)); }
};

class Reader {
public:
    Reader(const uint8_t* data, size_t length) : data(data), length(length) {}

    bool ok = true;

    uint8_t u8() {
        uint8_t value = 0;
        bytes(&value, 1);
        return value;
    }
    uint16_t u16() {
        uint8_t value[2] = {};
        bytes(value, sizeof(value));
        return static_cast<uint16_t>(value[0] | (value[1] << 8));
    }
    void bytes(uint8_t* out, size_t count) {
        if (!ok || length - offset < count) {
            ok = false;
            return;
        }
        memcpy(out, data + offset, count);
        offset += count;
    }
    void uuid(BleUuid* out) { bytes(out->bytes, sizeof(out->bytes)); }
    bool atEnd() const { return ok && offset == length; }

private:
    const uint8_t* data;
    size_t length;
    size_t offset = 0;
};

} // namespace

tt::std::vector<uint8_t> gatt_client_save_database(const GattClient* client) {
    Writer writer;
    writer.u8(DATABASE_FORMAT_VERSION);
    writer.u8(client->hasDatabaseHash ? 1 : 0);
    writer.bytes(client->databaseHash, GATT_DATABASE_HASH_SIZE);
    writer.u16(static_cast<uint16_t>(client->services.size()));
    writer.u16(static_cast<uint16_t>(client->characteristics.size()));
    writer.u16(static_cast<uint16_t>(client->descriptors.size()));
    for (const auto& service : client->services) {
        writer.uuid(service.uuid);
        writer.u16(static_cast<uint16_t>(service.characteristic_count));
    }
    for (const auto& characteristic : client->characteristics) {
        writer.uuid(characteristic.uuid);
        writer.u16(characteristic.handle);
        writer.u8(characteristic.properties);
        writer.u16(static_cast<uint16_t>(characteristic.descriptor_count));
    }
    for (const auto& descriptor : client->descriptors) {
        writer.uuid(descriptor.uuid);
        writer.u16(descriptor.handle);
    }
    return std::move(writer.data);
}

bool gatt_client_load_database(GattClient* client, const uint8_t* data, size_t length) {
    client->services.clear();
    client->characteristics.clear();
    client->descriptors.clear();
    client->hasDatabaseHash = false;

    Reader reader(data, length);
    if (reader.u8() != DATABASE_FORMAT_VERSION) {
        return false;
    }
    const bool has_hash = reader.u8() != 0;
    uint8_t hash[GATT_DATABASE_HASH_SIZE] = {};
    reader.bytes(hash, sizeof(hash));
    const uint16_t service_count = reader.u16();
    const uint16_t characteristic_count = reader.u16();
    const uint16_t descriptor_count = reader.u16();
    if (!reader.ok) {
        return false;
    }
    // Before the records are allocated, as the counts of damaged data can be large
    const size_t expected_length = DATABASE_HEADER_SIZE + service_count * DATABASE_SERVICE_SIZE +
        characteristic_count * DATABASE_CHARACTERISTIC_SIZE + descriptor_count * DATABASE_DESCRIPTOR_SIZE;
    if (length != expected_length) {
        return false;
    }

    // Sized first, as the pointers between the vectors must stay valid
    tt::std::vector<BleGattService> services(service_count);
    tt::std::vector<BleGattCharacteristic> characteristics(characteristic_count);
    tt::std::vector<BleGattDescriptor> descriptors(descriptor_count);
    size_t characteristic_index = 0;
    for (auto& service : services) {
        reader.uuid(&service.uuid);
        service.characteristic_count = reader.u16();
        if (service.characteristic_count > characteristic_count - characteristic_index) {
            return false;
        }
        service.characteristics = characteristics.data() + characteristic_index;
        characteristic_index += service.characteristic_count;
    }
    size_t descriptor_index = 0;
    for (auto& characteristic : characteristics) {
        reader.uuid(&characteristic.uuid);
        characteristic.handle = reader.u16();
        characteristic.properties = reader.u8();
        characteristic.descriptor_count = reader.u16();
        if (characteristic.descriptor_count > descriptor_count - descriptor_index) {
            return false;
        }
        characteristic.descriptors = descriptors.data() + descriptor_index;
        descriptor_index += characteristic.descriptor_count;
    }
    for (auto& descriptor : descriptors) {
        reader.uuid(&descriptor.uuid);
        descriptor.handle = reader.u16();
    }
    if (!reader.atEnd() || characteristic_index != characteristic_count || descriptor_index != descriptor_count) {
        return false;
    }

    // Moving keeps the buffers, so the pointers into them stay valid
    client->services = std::move(services);
    client->characteristics = std::move(characteristics);
    client->descriptors = std::move(descriptors);
    client->hasDatabaseHash = has_hash;
    memcpy(client->databaseHash, hash, sizeof(hash));
    return true;
}

GattStatus gatt_client_restore_or_discover(GattClient* client, const tt::std::vector<uint8_t>* cache, bool bonded, TickType_t timeout, bool* out_from_cache) {
    *out_from_cache = false;
    const uint16_t conn = client->connHandle.load();
    const GattClientApi* api = client->api;

    // Read without securing the link: a hash that needs security counts as none
    bool has_hash = false;
    // Whether the read told if the peer has a hash
    bool hash_known = false;
    uint8_t hash[GATT_DATABASE_HASH_SIZE] = {};
    GattOp* hash_op = nullptr;
    const GattStatus hash_status = runOp([api, conn](GattOp* op) {
        return api->read_by_uuid16(conn, UUID_DATABASE_HASH, op);
    }, timeout, &hash_op);
    if (hash_status == GattStatus::Ok) {
        has_hash = hash_op->value.size() == GATT_DATABASE_HASH_SIZE;
        hash_known = has_hash;
        if (has_hash) {
            memcpy(hash, hash_op->value.data(), GATT_DATABASE_HASH_SIZE);
        }
        releaseOp(hash_op);
    } else if (hash_status == GattStatus::NotConnected || hash_status == GattStatus::Timeout) {
        return hash_status;
    } else {
        hash_known = hash_status == GattStatus::NotFound || hash_status == GattStatus::InsufficientSecurity ||
            hash_status == GattStatus::NotPermitted;
    }

    if (cache != nullptr && gatt_client_load_database(client, cache->data(), cache->size())) {
        const bool valid = client->hasDatabaseHash
            ? has_hash && memcmp(client->databaseHash, hash, GATT_DATABASE_HASH_SIZE) == 0
            : hash_known && !has_hash && bonded;
        if (valid) {
            *out_from_cache = true;
            return GattStatus::Ok;
        }
        LOG_I(TAG, "Cached database is outdated");
    }

    const GattStatus status = gatt_client_discover(client, timeout);
    if (status == GattStatus::Ok) {
        client->hasDatabaseHash = has_hash;
        memcpy(client->databaseHash, hash, GATT_DATABASE_HASH_SIZE);
    }
    return status;
}

uint16_t gatt_client_find_characteristic(const GattClient* client, uint16_t uuid) {
    BleUuid wanted;
    ble_uuid_from_16(uuid, &wanted);
    const auto characteristic = std::find_if(client->characteristics.begin(), client->characteristics.end(), [&wanted](const BleGattCharacteristic& c) {
        return ble_uuid_equals(&c.uuid, &wanted);
    });
    return characteristic != client->characteristics.end() ? characteristic->handle : 0;
}

void gatt_client_subscribe_service_changed(GattClient* client, TickType_t timeout) {
    const uint16_t handle = gatt_client_find_characteristic(client, GATT_UUID_SERVICE_CHANGED);
    if (handle == 0) {
        return;
    }
    // A bonded peer keeps the subscription, so its indications can arrive when this fails
    const error_t error = transportSetNotify(client, handle, true, timeout);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Service Changed subscription failed: %s", error_to_string(error));
    }
}

// endregion
