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
    std::map<uint16_t, std::vector<uint8_t>> valuesByUuid;
    // The result of every read by UUID, unless Ok
    GattStatus uuidReadStatus = GattStatus::Ok;

    GattClient* client = nullptr;
    // The number of reads that fail for lack of security before the link is encrypted
    int insecureReads = 0;
    bool alwaysInsecure = false;
    bool securityFails = false;
    // Securing the link starts, and fails later
    bool securityFailsLater = false;
    // The link gets encrypted while the read fails for lack of security
    bool encryptDuringRead = false;
    bool hang = false;
    GattOp* hungOp = nullptr;

    int reads = 0;
    int serviceDiscoveries = 0;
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
    fake->serviceDiscoveries++;
    {
        const auto& source = fake->services;
        op->services.assign(source.begin(), source.end());
    }
    return complete(op);
}

GattStatus fakeDiscoverCharacteristics(uint16_t, uint16_t start, uint16_t, GattOp* op) {
    {
        const auto& source = fake->characteristics[start];
        op->characteristics.assign(source.begin(), source.end());
    }
    return complete(op);
}

GattStatus fakeDiscoverDescriptors(uint16_t, uint16_t value_handle, uint16_t end, GattOp* op) {
    fake->descriptorRanges.emplace_back(value_handle, end);
    {
        const auto& source = fake->descriptors[value_handle];
        op->descriptors.assign(source.begin(), source.end());
    }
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
    {
        const auto& source = value->second;
        op->value.assign(source.begin(), source.end());
    }
    return complete(op);
}

GattStatus fakeReadByUuid16(uint16_t, uint16_t uuid, GattOp* op) {
    if (fake->uuidReadStatus != GattStatus::Ok) {
        return complete(op, fake->uuidReadStatus);
    }
    auto value = fake->valuesByUuid.find(uuid);
    if (value == fake->valuesByUuid.end()) {
        return complete(op, GattStatus::NotFound);
    }
    {
        const auto& source = value->second;
        op->value.assign(source.begin(), source.end());
    }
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
    if (fake->securityFailsLater) {
        fake->client->securityFailed.store(true);
        return GattStatus::Ok;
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
    .read_by_uuid16 = fakeReadByUuid16,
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

TEST_CASE("gatt_client_secure encrypts the link") {
    Fixture fixture;
    fixture.client.securityFailed.store(true);
    CHECK(gatt_client_secure(&fixture.client));
    CHECK(fixture.client.encrypted.load());
    CHECK_EQ(fixture.stack.securityInitiations, 1);
    // Encrypted by the peer in the meantime
    CHECK(gatt_client_secure(&fixture.client));
    CHECK_EQ(fixture.stack.securityInitiations, 1);
    // An ended connection stays marked as encrypted
    fixture.client.connected.store(false);
    CHECK_FALSE(gatt_client_secure(&fixture.client));
}

TEST_CASE("gatt_client_secure stops waiting when securing the link fails") {
    Fixture fixture;
    fixture.client.securityTimeout = pdMS_TO_TICKS(60000);
    fixture.stack.securityFailsLater = true;
    const TickType_t start = xTaskGetTickCount();
    CHECK_FALSE(gatt_client_secure(&fixture.client));
    CHECK_LT(xTaskGetTickCount() - start, pdMS_TO_TICKS(10000));
    CHECK_EQ(fixture.stack.securityInitiations, 1);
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

TEST_CASE("gatt_client_discover skips the descriptors of a characteristic whose value ends the service") {
    Fixture fixture;
    fixture.stack.characteristics[11] = { { uuid16(0x2A00), 14, 15, BLE_GATT_PROPERTY_WRITE } };
    REQUIRE_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(100)), GattStatus::Ok);
    CHECK_EQ(fixture.stack.descriptorRanges, std::vector<std::pair<uint16_t, uint16_t>>({ { 3, 4 }, { 6, 10 } }));
    CHECK_EQ(fixture.client.services[1].characteristics[0].descriptor_count, 0);
}

namespace {

const std::vector<uint8_t> HASH_A(GATT_DATABASE_HASH_SIZE, 0xAA);
const std::vector<uint8_t> HASH_B(GATT_DATABASE_HASH_SIZE, 0xBB);

/** The database of the fixture, as cached with the hash, or without one */
tt::std::vector<uint8_t> cachedDatabase(const std::vector<uint8_t>* hash) {
    Fixture fixture;
    if (hash != nullptr) {
        fixture.stack.valuesByUuid[0x2B2A] = *hash;
    }
    bool from_cache = true;
    REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, nullptr, false, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
    CHECK_FALSE(from_cache);
    return gatt_client_save_database(&fixture.client);
}

} // namespace

TEST_CASE("A saved database loads with the same structure, pointers and hash") {
    Fixture fixture;
    fixture.stack.valuesByUuid[0x2B2A] = HASH_A;
    bool from_cache = true;
    REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, nullptr, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
    CHECK(fixture.client.hasDatabaseHash);
    const tt::std::vector<uint8_t> data = gatt_client_save_database(&fixture.client);

    GattClient loaded;
    REQUIRE(gatt_client_load_database(&loaded, data.data(), data.size()));
    CHECK(loaded.hasDatabaseHash);
    CHECK_EQ(std::vector<uint8_t>(loaded.databaseHash, loaded.databaseHash + GATT_DATABASE_HASH_SIZE), HASH_A);
    REQUIRE_EQ(loaded.services.size(), 2);
    CHECK(ble_uuid_equals(&loaded.services[1].uuid, &fixture.client.services[1].uuid));
    const BleGattService& heart_rate = loaded.services[0];
    REQUIRE_EQ(heart_rate.characteristic_count, 2);
    CHECK_EQ(heart_rate.characteristics, loaded.characteristics.data());
    CHECK_EQ(heart_rate.characteristics[0].properties, BLE_GATT_PROPERTY_NOTIFY | BLE_GATT_PROPERTY_READ);
    REQUIRE_EQ(heart_rate.characteristics[1].descriptor_count, 2);
    CHECK_EQ(heart_rate.characteristics[1].descriptors[1].handle, 8);
    CHECK_EQ(loaded.services[1].characteristics[0].handle, 13);
}

TEST_CASE("Loading rejects damaged data and leaves the database empty") {
    tt::std::vector<uint8_t> data = cachedDatabase(nullptr);
    GattClient loaded;
    CHECK_FALSE(gatt_client_load_database(&loaded, data.data(), data.size() - 1));
    CHECK(loaded.services.empty());
    data.push_back(0);
    CHECK_FALSE(gatt_client_load_database(&loaded, data.data(), data.size()));
    data.pop_back();
    data[0] = 0xFF;
    CHECK_FALSE(gatt_client_load_database(&loaded, data.data(), data.size()));
    CHECK(loaded.characteristics.empty());
}

TEST_CASE("Loading rejects counts that the data doesn't hold") {
    // Version, no hash, a hash of zeros and the largest counts
    tt::std::vector<uint8_t> data(2 + GATT_DATABASE_HASH_SIZE, 0);
    data[0] = 1;
    data.insert(data.end(), 6, 0xFF);
    GattClient loaded;
    CHECK_FALSE(gatt_client_load_database(&loaded, data.data(), data.size()));
    CHECK(loaded.services.empty());
}

TEST_CASE("The cache is used when the Database Hash is unchanged") {
    const tt::std::vector<uint8_t> cache = cachedDatabase(&HASH_A);
    Fixture fixture;
    fixture.stack.valuesByUuid[0x2B2A] = HASH_A;
    bool from_cache = false;
    REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, false, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
    CHECK(from_cache);
    CHECK_EQ(fixture.stack.serviceDiscoveries, 0);
    CHECK_EQ(fixture.client.services.size(), 2);
}

TEST_CASE("The database is discovered when the Database Hash changed or disappeared") {
    const tt::std::vector<uint8_t> cache = cachedDatabase(&HASH_A);
    Fixture fixture;
    bool from_cache = true;

    SUBCASE("changed") {
        fixture.stack.valuesByUuid[0x2B2A] = HASH_B;
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK(fixture.client.hasDatabaseHash);
        CHECK_EQ(std::vector<uint8_t>(fixture.client.databaseHash, fixture.client.databaseHash + GATT_DATABASE_HASH_SIZE), HASH_B);
    }
    SUBCASE("disappeared") {
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK_FALSE(fixture.client.hasDatabaseHash);
    }
    CHECK_FALSE(from_cache);
    CHECK_EQ(fixture.stack.serviceDiscoveries, 1);
}

TEST_CASE("Without a Database Hash the cache is only used for a bonded peer") {
    const tt::std::vector<uint8_t> cache = cachedDatabase(nullptr);
    Fixture fixture;
    bool from_cache = false;

    SUBCASE("bonded") {
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK(from_cache);
        CHECK_EQ(fixture.stack.serviceDiscoveries, 0);
    }
    SUBCASE("not bonded") {
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, false, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK_FALSE(from_cache);
        CHECK_EQ(fixture.stack.serviceDiscoveries, 1);
    }
    SUBCASE("the read of the hash failed") {
        fixture.stack.uuidReadStatus = GattStatus::Busy;
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK_FALSE(from_cache);
        CHECK_EQ(fixture.stack.serviceDiscoveries, 1);
    }
    SUBCASE("the hash needs a secure link") {
        fixture.stack.uuidReadStatus = GattStatus::InsufficientSecurity;
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK(from_cache);
        CHECK_EQ(fixture.stack.serviceDiscoveries, 0);
    }
    SUBCASE("the peer got a hash") {
        fixture.stack.valuesByUuid[0x2B2A] = HASH_A;
        REQUIRE_EQ(gatt_client_restore_or_discover(&fixture.client, &cache, true, pdMS_TO_TICKS(100), &from_cache), GattStatus::Ok);
        CHECK_FALSE(from_cache);
        CHECK_EQ(fixture.stack.serviceDiscoveries, 1);
    }
}

TEST_CASE("Service Changed is found and its indications are enabled") {
    Fixture fixture;
    fixture.stack.services.push_back({ uuid16(0x1801), 16, 19 });
    fixture.stack.characteristics[16] = { { uuid16(GATT_UUID_SERVICE_CHANGED), 17, 18, BLE_GATT_PROPERTY_INDICATE } };
    fixture.stack.descriptors[18] = { descriptor(0x2902, 19) };
    REQUIRE_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(100)), GattStatus::Ok);

    CHECK_EQ(gatt_client_find_characteristic(&fixture.client, GATT_UUID_SERVICE_CHANGED), 18);
    gatt_client_subscribe_service_changed(&fixture.client, pdMS_TO_TICKS(100));
    CHECK_EQ(fixture.stack.writtenHandle, 19);
    CHECK_EQ(fixture.stack.written, std::vector<uint8_t>({ 0x02, 0x00 }));
}

TEST_CASE("Without Service Changed nothing is written") {
    Fixture fixture;
    REQUIRE_EQ(gatt_client_discover(&fixture.client, pdMS_TO_TICKS(100)), GattStatus::Ok);
    CHECK_EQ(gatt_client_find_characteristic(&fixture.client, GATT_UUID_SERVICE_CHANGED), 0);
    gatt_client_subscribe_service_changed(&fixture.client, pdMS_TO_TICKS(100));
    CHECK_EQ(fixture.stack.writtenHandle, 0);
}
