#include "doctest.h"

#include <bluetooth/ble_gatt_client.h>

#include <cstring>
#include <map>
#include <vector>

namespace {

constexpr uint16_t CONN = 7;

/** A Bluetooth stack that completes procedures at once, unless told to never complete them */
struct FakeStack {
    std::vector<GattFoundService> services;
    std::map<uint16_t, std::vector<GattFoundCharacteristic>> characteristics; // by service start
    std::map<uint16_t, std::vector<BleGattDescriptor>> descriptors; // by value handle
    std::map<uint16_t, std::vector<uint8_t>> values;

    GattClient* client = nullptr;
    // The number of reads that fail for lack of security before the link is encrypted
    int insecureReads = 0;
    bool alwaysInsecure = false;
    bool securityFails = false;
    // The link gets encrypted while the read fails for lack of security
    bool encryptDuringRead = false;
    bool hang = false;
    GattOp* hungOp = nullptr;

    int reads = 0;
    int securityInitiations = 0;
    std::vector<std::pair<uint16_t, uint16_t>> descriptorRanges;
    uint16_t writtenHandle = 0;
    std::vector<uint8_t> written;
    bool writeWaited = false;
    bool writtenWithoutResponse = false;
};

FakeStack* fake = nullptr;

GattStatus complete(GattOp* op, GattStatus status = GattStatus::Ok) {
    if (fake->hang) {
        fake->hungOp = op;
        return GattStatus::Ok;
    }
    gatt_op_finish(op, status);
    return GattStatus::Ok;
}

GattStatus fakeExchangeMtu(uint16_t, GattOp* op) {
    op->mtu = 247;
    return complete(op);
}

GattStatus fakeDiscoverServices(uint16_t, GattOp* op) {
    op->services = fake->services;
    return complete(op);
}

GattStatus fakeDiscoverCharacteristics(uint16_t, uint16_t start, uint16_t, GattOp* op) {
    op->characteristics = fake->characteristics[start];
    return complete(op);
}

GattStatus fakeDiscoverDescriptors(uint16_t, uint16_t value_handle, uint16_t end, GattOp* op) {
    fake->descriptorRanges.emplace_back(value_handle, end);
    op->descriptors = fake->descriptors[value_handle];
    return complete(op);
}

GattStatus fakeRead(uint16_t, uint16_t handle, GattOp* op) {
    fake->reads++;
    if (fake->alwaysInsecure || (!fake->client->encrypted.load() && fake->insecureReads > 0)) {
        if (fake->insecureReads > 0) fake->insecureReads--;
        if (fake->encryptDuringRead) fake->client->encrypted.store(true);
        return complete(op, GattStatus::InsufficientSecurity);
    }
    auto value = fake->values.find(handle);
    if (value == fake->values.end()) {
        return complete(op, GattStatus::NotFound);
    }
    op->value = value->second;
    return complete(op);
}

GattStatus fakeWrite(uint16_t, uint16_t handle, const uint8_t* data, size_t length, GattOp* op) {
    fake->writtenHandle = handle;
    fake->written.assign(data, data + length);
    fake->writtenWithoutResponse = false;
    fake->writeWaited = op != nullptr;
    return op != nullptr ? complete(op) : GattStatus::Ok;
}

GattStatus fakeWriteNoResponse(uint16_t, uint16_t handle, const uint8_t* data, size_t length) {
    fake->writtenHandle = handle;
    fake->written.assign(data, data + length);
    fake->writtenWithoutResponse = true;
    return GattStatus::Ok;
}

GattStatus fakeInitiateSecurity(uint16_t) {
    fake->securityInitiations++;
    if (fake->securityFails) {
        return GattStatus::Failed;
    }
    fake->client->encrypted.store(true);
    return GattStatus::Ok;
}

uint16_t fakeGetMtu(uint16_t) {
    return 23;
}

GattStatus fakeTerminate(uint16_t) {
    fake->client->connected.store(false);
    return GattStatus::Ok;
}

GattStatus fakeGetRssi(uint16_t, int8_t* out_rssi) {
    *out_rssi = -60;
    return GattStatus::Ok;
}

GattStatus fakeSetConnectionParams(uint16_t, const BleConnectionParams*) {
    return GattStatus::Ok;
}

GattStatus fakeSetPhy(uint16_t, uint8_t) {
    return GattStatus::Busy;
}

GattStatus fakeSetDataLength(uint16_t, uint16_t) {
    return GattStatus::Ok;
}

const GattClientApi FAKE_API = {
    .exchange_mtu = fakeExchangeMtu,
    .discover_services = fakeDiscoverServices,
    .discover_characteristics = fakeDiscoverCharacteristics,
    .discover_descriptors = fakeDiscoverDescriptors,
    .read = fakeRead,
    .write = fakeWrite,
    .write_no_response = fakeWriteNoResponse,
    .initiate_security = fakeInitiateSecurity,
    .get_mtu = fakeGetMtu,
    .terminate = fakeTerminate,
    .get_rssi = fakeGetRssi,
    .set_connection_params = fakeSetConnectionParams,
    .set_phy = fakeSetPhy,
    .set_data_length = fakeSetDataLength,
};

BleUuid uuid16(uint16_t value) {
    BleUuid uuid;
    ble_uuid_from_16(value, &uuid);
    return uuid;
}

BleGattDescriptor descriptor(uint16_t uuid, uint16_t handle) {
    BleGattDescriptor result;
    result.uuid = uuid16(uuid);
    result.handle = handle;
    return result;
}

/**
 * A heart rate service (handles 1 to 10) with a measurement that notifies and a control point
 * that indicates, and a vendor service (11 to 15) with one characteristic.
 */
struct Fixture {
    FakeStack stack;
    GattClient client;

    Fixture() {
        fake = &stack;
        stack.client = &client;
        client.api = &FAKE_API;
        client.connHandle.store(CONN);
        client.connected.store(true);
        client.securityTimeout = pdMS_TO_TICKS(500);
        client.encryptedSettleTime = 0;

        BleUuid vendor;
        REQUIRE(ble_uuid_parse("6e400001-b5a3-f393-e0a9-e50e24dcca9e", &vendor));
        stack.services = { { uuid16(0x180D), 1, 10 }, { vendor, 11, 15 } };
        // Out of order, as a stack may report them
        stack.characteristics[1] = {
            { uuid16(0x2A39), 5, 6, BLE_GATT_PROPERTY_INDICATE },
            { uuid16(0x2A37), 2, 3, BLE_GATT_PROPERTY_NOTIFY | BLE_GATT_PROPERTY_READ },
        };
        stack.characteristics[11] = { { uuid16(0x2A00), 12, 13, BLE_GATT_PROPERTY_WRITE } };
        stack.descriptors[3] = { descriptor(0x2902, 4) };
        stack.descriptors[6] = { descriptor(0x2902, 7), descriptor(0x2901, 8) };
        stack.values[3] = { 0x00, 72 };
    }

    ~Fixture() {
        fake = nullptr;
    }
};

} // namespace

TEST_CASE("gatt_client_discover builds the database with its pointers") {
    Fixture fixture;
    REQUIRE_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(100)), GattStatus::Ok);

    // Each characteristic's descriptors lie between its value and the next definition or the end of the service
    CHECK_EQ(fixture.stack.descriptorRanges, std::vector<std::pair<uint16_t, uint16_t>>({ { 3, 4 }, { 6, 10 }, { 13, 15 } }));

    REQUIRE_EQ(fixture.client.services.size(), 2);
    const BleGattService& heart_rate = fixture.client.services[0];
    REQUIRE_EQ(heart_rate.characteristic_count, 2);
    CHECK_EQ(heart_rate.characteristics[0].handle, 3);
    CHECK_EQ(heart_rate.characteristics[1].handle, 6);
    REQUIRE_EQ(heart_rate.characteristics[1].descriptor_count, 2);
    CHECK_EQ(heart_rate.characteristics[1].descriptors[1].handle, 8);
    const BleGattService& vendor = fixture.client.services[1];
    REQUIRE_EQ(vendor.characteristic_count, 1);
    CHECK_EQ(vendor.characteristics[0].handle, 13);
    CHECK_EQ(vendor.characteristics[0].descriptor_count, 0);
}

TEST_CASE("gatt_client_discover reports a failed procedure") {
    Fixture fixture;
    fixture.stack.hang = true;
    CHECK_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(20)), GattStatus::Timeout);
    // The stack completes after the timeout, which must not touch freed memory
    REQUIRE(fixture.stack.hungOp != nullptr);
    gatt_op_finish(fixture.stack.hungOp, GattStatus::Ok);
}

TEST_CASE("The transport reads after securing the link when the peer requires it") {
    Fixture fixture;
    REQUIRE_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(100)), GattStatus::Ok);
    fixture.stack.insecureReads = 1;

    uint8_t value[4];
    size_t length = 0;
    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.read(&fixture.client, 3, value, sizeof(value), &length, pdMS_TO_TICKS(100)), ERROR_NONE);
    CHECK_EQ(length, 2);
    CHECK_EQ(value[1], 72);
    CHECK_EQ(fixture.stack.reads, 2);
    CHECK_EQ(fixture.stack.securityInitiations, 1);
}

TEST_CASE("The transport reads again when the link got encrypted while the read failed") {
    Fixture fixture;
    fixture.stack.insecureReads = 1;
    fixture.stack.encryptDuringRead = true;

    uint8_t value[4];
    size_t length = 0;
    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.read(&fixture.client, 3, value, sizeof(value), &length, pdMS_TO_TICKS(100)), ERROR_NONE);
    CHECK_EQ(fixture.stack.reads, 2);
    CHECK_EQ(fixture.stack.securityInitiations, 0);
}

TEST_CASE("The transport gives up when the link can't be secured") {
    Fixture fixture;
    fixture.stack.insecureReads = 2;
    fixture.stack.securityFails = true;

    uint8_t value[4];
    size_t length = 0;
    CHECK_EQ(GATT_CLIENT_TRANSPORT.read(&fixture.client, 3, value, sizeof(value), &length, pdMS_TO_TICKS(100)), ERROR_NOT_ALLOWED);
    CHECK_EQ(fixture.stack.reads, 1);
    CHECK_EQ(fixture.stack.securityInitiations, 1);
}

TEST_CASE("The transport doesn't secure an encrypted link again") {
    Fixture fixture;
    // The peer requires more than the encryption it has, e.g. authentication with a passkey
    fixture.client.encrypted.store(true);
    fixture.stack.alwaysInsecure = true;
    uint8_t value[4];
    size_t length = 0;
    CHECK_EQ(GATT_CLIENT_TRANSPORT.read(&fixture.client, 3, value, sizeof(value), &length, pdMS_TO_TICKS(100)), ERROR_NOT_ALLOWED);
    CHECK_EQ(fixture.stack.reads, 1);
    CHECK_EQ(fixture.stack.securityInitiations, 0);
}

TEST_CASE("The transport enables notifications, or indications when a characteristic can't notify") {
    Fixture fixture;
    REQUIRE_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(100)), GattStatus::Ok);

    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.set_notify(&fixture.client, 3, true, pdMS_TO_TICKS(100)), ERROR_NONE);
    CHECK_EQ(fixture.stack.writtenHandle, 4);
    CHECK_EQ(fixture.stack.written, std::vector<uint8_t>({ 0x01, 0x00 }));

    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.set_notify(&fixture.client, 6, true, pdMS_TO_TICKS(100)), ERROR_NONE);
    CHECK_EQ(fixture.stack.writtenHandle, 7);
    CHECK_EQ(fixture.stack.written, std::vector<uint8_t>({ 0x02, 0x00 }));

    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.set_notify(&fixture.client, 3, false, pdMS_TO_TICKS(100)), ERROR_NONE);
    CHECK_EQ(fixture.stack.written, std::vector<uint8_t>({ 0x00, 0x00 }));

    CHECK_EQ(GATT_CLIENT_TRANSPORT.set_notify(&fixture.client, 13, true, pdMS_TO_TICKS(100)), ERROR_NOT_SUPPORTED);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.set_notify(&fixture.client, 99, true, pdMS_TO_TICKS(100)), ERROR_NOT_FOUND);
}

TEST_CASE("The transport writes with and without response") {
    Fixture fixture;
    const uint8_t data[] = { 1, 2, 3 };
    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.write(&fixture.client, 13, data, sizeof(data), true, pdMS_TO_TICKS(100)), ERROR_NONE);
    CHECK(fixture.stack.writeWaited);

    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.write(&fixture.client, 13, data, sizeof(data), true, 0), ERROR_NONE);
    CHECK_FALSE(fixture.stack.writeWaited);

    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.write(&fixture.client, 13, data, sizeof(data), false, 0), ERROR_NONE);
    CHECK(fixture.stack.writtenWithoutResponse);

    // A write without response must fit in one packet: MTU - 3 bytes
    const std::vector<uint8_t> long_data(21, 0);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.write(&fixture.client, 13, long_data.data(), long_data.size(), false, 0), ERROR_INVALID_ARGUMENT);
    const std::vector<uint8_t> too_long(GATT_MAX_ATTRIBUTE_SIZE + 1, 0);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.write(&fixture.client, 13, too_long.data(), too_long.size(), true, 0), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("The transport reports the link and refuses operations once it's gone") {
    Fixture fixture;
    CHECK(GATT_CLIENT_TRANSPORT.is_connected(&fixture.client));
    int8_t rssi = 0;
    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.get_rssi(&fixture.client, &rssi), ERROR_NONE);
    CHECK_EQ(rssi, -60);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.set_phy(&fixture.client, BLE_PHY_2M), ERROR_RESOURCE_BUSY);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.get_mtu(&fixture.client), 23);

    REQUIRE_EQ(GATT_CLIENT_TRANSPORT.disconnect(&fixture.client), ERROR_NONE);
    CHECK_FALSE(GATT_CLIENT_TRANSPORT.is_connected(&fixture.client));
    uint8_t value[4];
    size_t length = 0;
    CHECK_EQ(GATT_CLIENT_TRANSPORT.read(&fixture.client, 3, value, sizeof(value), &length, pdMS_TO_TICKS(100)), ERROR_INVALID_STATE);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.get_rssi(&fixture.client, &rssi), ERROR_INVALID_STATE);
    CHECK_EQ(GATT_CLIENT_TRANSPORT.disconnect(&fixture.client), ERROR_INVALID_STATE);
}
