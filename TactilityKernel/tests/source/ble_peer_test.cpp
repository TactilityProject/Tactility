#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_peer.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

// region Fake transport

struct FakeTransport {
    std::vector<uint8_t> written;
    uint16_t writtenHandle = 0;
    uint16_t notifyHandle = 0;
    bool notifyEnabled = false;
    bool disconnected = false;
    BleConnectionParams connectionParams {};
    uint8_t phyMask = 0;
};

error_t fakeRead(void*, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t) {
    const uint8_t value[] = { static_cast<uint8_t>(handle), 0x42, 0x43 };
    *out_length = sizeof(value);
    memcpy(data, value, capacity < sizeof(value) ? capacity : sizeof(value));
    return ERROR_NONE;
}

error_t fakeWrite(void* context, uint16_t handle, const uint8_t* data, size_t length, bool, TickType_t) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->writtenHandle = handle;
    transport->written.assign(data, data + length);
    return ERROR_NONE;
}

error_t fakeSetNotify(void* context, uint16_t handle, bool enabled, TickType_t) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->notifyHandle = handle;
    transport->notifyEnabled = enabled;
    return ERROR_NONE;
}

uint16_t fakeGetMtu(void*) {
    return 185;
}

error_t fakeDisconnect(void* context) {
    static_cast<FakeTransport*>(context)->disconnected = true;
    return ERROR_NONE;
}

bool fakeIsConnected(void* context) {
    return !static_cast<FakeTransport*>(context)->disconnected;
}

error_t fakeGetRssi(void*, int8_t* out_rssi) {
    *out_rssi = -42;
    return ERROR_NONE;
}

error_t fakeSetConnectionParams(void* context, const BleConnectionParams* params) {
    static_cast<FakeTransport*>(context)->connectionParams = *params;
    return ERROR_NONE;
}

error_t fakeSetPhy(void* context, uint8_t phy_mask) {
    static_cast<FakeTransport*>(context)->phyMask = phy_mask;
    return ERROR_NONE;
}

const BlePeerTransportApi fakeTransportApi = {
    .read = fakeRead,
    .write = fakeWrite,
    .set_notify = fakeSetNotify,
    .get_mtu = fakeGetMtu,
    .disconnect = fakeDisconnect,
    .is_connected = fakeIsConnected,
    .get_rssi = fakeGetRssi,
    .set_connection_params = fakeSetConnectionParams,
    .set_phy = fakeSetPhy,
    .set_data_length = nullptr,
};

// endregion

// region Drivers

struct DriverLog {
    std::vector<uint8_t> notified;
    uint16_t notifiedHandle = 0;
};

DriverLog heartRateLog;

void heartRateOnNotify(Device*, uint16_t handle, const uint8_t* data, size_t length) {
    heartRateLog.notifiedHandle = handle;
    heartRateLog.notified.assign(data, data + length);
}

const BlePeerDriverApi heartRateApi = {
    .on_notify = heartRateOnNotify,
};

Driver heartRateDriver = {
    .name = "test_heart_rate",
    .compatible = (const char*[]) { "ble,svc:180d", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &heartRateApi,
    .device_type = &BLE_PEER_TYPE,
    .internal = nullptr,
};

const BlePeerDriverApi vendorApi = {
    .on_notify = nullptr,
};

Driver vendorDriver = {
    .name = "test_vendor",
    .compatible = (const char*[]) { "ble,svc:6e400001-b5a3-f393-e0a9-e50e24dcca9e", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &vendorApi,
    .device_type = &BLE_PEER_TYPE,
    .internal = nullptr,
};

// endregion

// region Peer

struct Peer {
    FakeTransport transport;
    BleGattDescriptor cccd {};
    BleGattCharacteristic measurement {};
    std::vector<BleGattService> services;
    BlePeerConfig config {};
    Device* device = nullptr;

    /** Creates the peer device and adds and starts it */
    error_t addStart() {
        REQUIRE_EQ(device_create(nullptr, "ble_peer_test", &config, sizeof(config), &device), ERROR_NONE);
        const error_t error = ble_peer_add_start(device);
        if (error != ERROR_NONE) {
            device_destroy(device);
            device = nullptr;
        }
        return error;
    }

    error_t destroy() {
        const error_t error = device_destroy(device);
        if (error == ERROR_NONE) {
            device = nullptr;
        }
        return error;
    }

    explicit Peer(std::initializer_list<const char*> serviceUuids) {
        ble_uuid_from_16(0x2902, &cccd.uuid);
        cccd.handle = 13;
        ble_uuid_from_16(0x2A37, &measurement.uuid);
        measurement.handle = 12;
        measurement.properties = BLE_GATT_PROPERTY_NOTIFY;
        measurement.descriptors = &cccd;
        measurement.descriptor_count = 1;
        for (const char* text : serviceUuids) {
            BleGattService service {};
            REQUIRE(ble_uuid_parse(text, &service.uuid));
            service.characteristics = &measurement;
            service.characteristic_count = 1;
            services.push_back(service);
        }
        const BtAddr addr = { 1, 2, 3, 4, 5, 6 };
        memcpy(config.addr, addr, BT_ADDR_LEN);
        config.name = "Sensor";
        config.services = services.data();
        config.service_count = services.size();
        config.transport = &fakeTransportApi;
        config.transport_context = &transport;
    }

    ~Peer() {
        if (device != nullptr) {
            device_destroy(device);
        }
    }
};

struct DriverFixture {
    DriverFixture() {
        heartRateLog = {};
        REQUIRE_EQ(driver_construct_add(&heartRateDriver), ERROR_NONE);
        REQUIRE_EQ(driver_construct_add(&vendorDriver), ERROR_NONE);
    }

    ~DriverFixture() {
        driver_remove_destruct(&vendorDriver);
        driver_remove_destruct(&heartRateDriver);
    }
};

// endregion

} // namespace

TEST_CASE("ble_uuid_parse reads short and long UUIDs") {
    BleUuid uuid;
    uint16_t value = 0;
    REQUIRE(ble_uuid_parse("180D", &uuid));
    CHECK(ble_uuid_to_16(&uuid, &value));
    CHECK_EQ(value, 0x180D);

    REQUIRE(ble_uuid_parse("0000180d-0000-1000-8000-00805f9b34fb", &uuid));
    CHECK(ble_uuid_to_16(&uuid, &value));
    CHECK_EQ(value, 0x180D);

    REQUIRE(ble_uuid_parse("6E400001-B5A3-F393-E0A9-E50E24DCCA9E", &uuid));
    CHECK_FALSE(ble_uuid_to_16(&uuid, &value));
    CHECK_EQ(uuid.bytes[0], 0x9E);
    CHECK_EQ(uuid.bytes[15], 0x6E);
    char text[BLE_UUID_STRING_LENGTH + 1];
    ble_uuid_to_string(&uuid, text);
    CHECK_EQ(std::string(text), "6e400001-b5a3-f393-e0a9-e50e24dcca9e");

    BleUuid heartRate;
    ble_uuid_from_16(0x180D, &heartRate);
    ble_uuid_to_string(&heartRate, text);
    CHECK_EQ(std::string(text), "180d");
}

TEST_CASE("ble_uuid_parse rejects text that is not a UUID") {
    BleUuid uuid;
    CHECK_FALSE(ble_uuid_parse("", &uuid));
    CHECK_FALSE(ble_uuid_parse("18", &uuid));
    CHECK_FALSE(ble_uuid_parse("180g", &uuid));
    CHECK_FALSE(ble_uuid_parse("6e400001b5a3-f393-e0a9-e50e24dcca9e0", &uuid));
    CHECK_FALSE(ble_uuid_parse("6e400001-b5a3-f393-e0a9-e50e24dcca9", &uuid));
    CHECK_FALSE(ble_uuid_parse("0000180d----00001000800000805f9b34fb", &uuid));
}

TEST_CASE("ble_peer_add_start binds the driver of a service and passes notifications") {
    DriverFixture drivers;
    Peer peer({ "1800", "180d" });
    REQUIRE_EQ(peer.addStart(), ERROR_NONE);
    CHECK_EQ(device_get_driver(peer.device), &heartRateDriver);
    CHECK(device_is_ready(peer.device));

    const uint8_t measurement[] = { 0x00, 72 };
    ble_peer_notify(peer.device, 12, measurement, sizeof(measurement));
    CHECK_EQ(heartRateLog.notifiedHandle, 12);
    CHECK_EQ(heartRateLog.notified, std::vector<uint8_t>({ 0x00, 72 }));

    REQUIRE_EQ(peer.destroy(), ERROR_NONE);
}

TEST_CASE("ble_peer_add_start prefers the driver of a 128-bit service") {
    DriverFixture drivers;
    Peer peer({ "180d", "6e400001-b5a3-f393-e0a9-e50e24dcca9e" });
    REQUIRE_EQ(peer.addStart(), ERROR_NONE);
    CHECK_EQ(device_get_driver(peer.device), &vendorDriver);
    REQUIRE_EQ(peer.destroy(), ERROR_NONE);
}

TEST_CASE("ble_peer_add_start fails without a driver for the services") {
    DriverFixture drivers;
    Peer peer({ "1800", "1819" });
    CHECK_EQ(peer.addStart(), ERROR_NOT_FOUND);
}

TEST_CASE("ble_peer functions find attributes and go through the transport") {
    DriverFixture drivers;
    Peer peer({ "180d" });
    REQUIRE_EQ(peer.addStart(), ERROR_NONE);

    BtAddr addr;
    ble_peer_get_address(peer.device, addr);
    CHECK_EQ(addr[5], 6);
    CHECK_EQ(std::string(ble_peer_get_name(peer.device)), "Sensor");

    BleUuid uuid;
    ble_uuid_from_16(0x180D, &uuid);
    const BleGattService* service = ble_peer_find_service(peer.device, &uuid);
    REQUIRE(service != nullptr);
    ble_uuid_from_16(0x2A37, &uuid);
    const BleGattCharacteristic* characteristic = ble_gatt_service_find_characteristic(service, &uuid);
    REQUIRE(characteristic != nullptr);
    ble_uuid_from_16(0x2902, &uuid);
    CHECK_NE(ble_gatt_characteristic_find_descriptor(characteristic, &uuid), nullptr);
    ble_uuid_from_16(0x2908, &uuid);
    CHECK_EQ(ble_gatt_characteristic_find_descriptor(characteristic, &uuid), nullptr);

    uint8_t value[2];
    size_t length = 0;
    REQUIRE_EQ(ble_peer_read(peer.device, characteristic->handle, value, sizeof(value), &length, 0), ERROR_NONE);
    CHECK_EQ(length, 3);
    CHECK_EQ(value[0], 12);
    CHECK_EQ(value[1], 0x42);

    const uint8_t command[] = { 1 };
    REQUIRE_EQ(ble_peer_write(peer.device, 20, command, sizeof(command), true, 0), ERROR_NONE);
    CHECK_EQ(peer.transport.writtenHandle, 20);
    CHECK_EQ(peer.transport.written, std::vector<uint8_t>({ 1 }));

    REQUIRE_EQ(ble_peer_set_notify(peer.device, characteristic->handle, true, 0), ERROR_NONE);
    CHECK(peer.transport.notifyEnabled);
    CHECK_EQ(peer.transport.notifyHandle, 12);
    CHECK_EQ(ble_peer_get_mtu(peer.device), 185);
    REQUIRE_EQ(ble_peer_disconnect(peer.device), ERROR_NONE);
    CHECK(peer.transport.disconnected);

    REQUIRE_EQ(peer.destroy(), ERROR_NONE);
}

TEST_CASE("ble_peer link functions check their arguments and go through the transport") {
    DriverFixture drivers;
    Peer peer({ "180d" });
    REQUIRE_EQ(peer.addStart(), ERROR_NONE);

    CHECK(ble_peer_is_connected(peer.device));
    int8_t rssi = 0;
    REQUIRE_EQ(ble_peer_get_rssi(peer.device, &rssi), ERROR_NONE);
    CHECK_EQ(rssi, -42);

    BleConnectionParams params = { .interval_min = 6, .interval_max = 12, .latency = 0, .supervision_timeout = 400 };
    REQUIRE_EQ(ble_peer_set_connection_params(peer.device, &params), ERROR_NONE);
    CHECK_EQ(peer.transport.connectionParams.interval_max, 12);
    BleConnectionParams too_short = { .interval_min = 5, .interval_max = 12, .latency = 0, .supervision_timeout = 400 };
    CHECK_EQ(ble_peer_set_connection_params(peer.device, &too_short), ERROR_INVALID_ARGUMENT);
    BleConnectionParams inverted = { .interval_min = 24, .interval_max = 12, .latency = 0, .supervision_timeout = 400 };
    CHECK_EQ(ble_peer_set_connection_params(peer.device, &inverted), ERROR_INVALID_ARGUMENT);

    REQUIRE_EQ(ble_peer_set_phy(peer.device, BLE_PHY_2M), ERROR_NONE);
    CHECK_EQ(peer.transport.phyMask, BLE_PHY_2M);
    CHECK_EQ(ble_peer_set_phy(peer.device, 0), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(ble_peer_set_phy(peer.device, 0x08), ERROR_INVALID_ARGUMENT);

    CHECK_EQ(ble_peer_set_data_length(peer.device, 251), ERROR_NOT_SUPPORTED);

    REQUIRE_EQ(ble_peer_disconnect(peer.device), ERROR_NONE);
    CHECK_FALSE(ble_peer_is_connected(peer.device));
    REQUIRE_EQ(peer.destroy(), ERROR_NONE);
}

TEST_CASE("ble_peer_is_supported finds a driver for an advertised service") {
    DriverFixture drivers;
    BleUuid services[2];
    ble_uuid_from_16(0x1819, &services[0]);
    ble_uuid_from_16(0x180D, &services[1]);
    CHECK(ble_peer_is_supported(services, 2));
    CHECK_FALSE(ble_peer_is_supported(services, 1));
    CHECK_FALSE(ble_peer_is_supported(nullptr, 0));
}
