#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/power_supply.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr uint16_t BATTERY_LEVEL_HANDLE = 40;
constexpr uint16_t REPORT_MAP_HANDLE = 50;
constexpr uint16_t INPUT_REPORT_HANDLE = 52;

struct FakeGatt {
    std::map<uint16_t, std::vector<uint8_t>> values;
    std::vector<uint16_t> subscribed;
};

error_t fakeRead(void* context, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t) {
    auto* gatt = static_cast<FakeGatt*>(context);
    auto entry = gatt->values.find(handle);
    if (entry == gatt->values.end()) {
        return ERROR_NOT_FOUND;
    }
    *out_length = entry->second.size();
    memcpy(data, entry->second.data(), std::min(capacity, entry->second.size()));
    return ERROR_NONE;
}

error_t fakeWrite(void*, uint16_t, const uint8_t*, size_t, bool, TickType_t) {
    return ERROR_NONE;
}

error_t fakeSetNotify(void* context, uint16_t handle, bool enabled, TickType_t) {
    auto* gatt = static_cast<FakeGatt*>(context);
    if (enabled) {
        gatt->subscribed.push_back(handle);
    } else {
        std::erase(gatt->subscribed, handle);
    }
    return ERROR_NONE;
}

uint16_t fakeGetMtu(void*) {
    return 23;
}

error_t fakeDisconnect(void*) {
    return ERROR_NONE;
}

bool fakeIsConnected(void*) {
    return true;
}

const BlePeerTransportApi FAKE_TRANSPORT_API = {
    .read = fakeRead,
    .write = fakeWrite,
    .set_notify = fakeSetNotify,
    .get_mtu = fakeGetMtu,
    .disconnect = fakeDisconnect,
    .is_connected = fakeIsConnected,
    .get_rssi = nullptr,
    .set_connection_params = nullptr,
    .set_phy = nullptr,
    .set_data_length = nullptr,
};

/** A peer with the Battery service, and optionally the HID service before it */
struct BatteryPeer {
    FakeGatt gatt;
    BleGattCharacteristic batteryCharacteristics[1] {};
    BleGattCharacteristic hidCharacteristics[2] {};
    BleGattService services[2] {};
    BlePeerConfig config {};
    Device device {};

    explicit BatteryPeer(bool withHid) {
        ble_uuid_from_16(0x2A19, &batteryCharacteristics[0].uuid);
        batteryCharacteristics[0].handle = BATTERY_LEVEL_HANDLE;
        batteryCharacteristics[0].properties = BLE_GATT_PROPERTY_READ | BLE_GATT_PROPERTY_NOTIFY;
        ble_uuid_from_16(0x2A4B, &hidCharacteristics[0].uuid);
        hidCharacteristics[0].handle = REPORT_MAP_HANDLE;
        hidCharacteristics[0].properties = BLE_GATT_PROPERTY_READ;
        ble_uuid_from_16(0x2A4D, &hidCharacteristics[1].uuid);
        hidCharacteristics[1].handle = INPUT_REPORT_HANDLE;
        hidCharacteristics[1].properties = BLE_GATT_PROPERTY_READ | BLE_GATT_PROPERTY_NOTIFY;

        // Battery comes first, as on many keyboards, and HID must still bind
        size_t count = 0;
        ble_uuid_from_16(0x180F, &services[count].uuid);
        services[count].characteristics = batteryCharacteristics;
        services[count].characteristic_count = 1;
        count++;
        if (withHid) {
            ble_uuid_from_16(0x1812, &services[count].uuid);
            services[count].characteristics = hidCharacteristics;
            services[count].characteristic_count = 2;
            count++;
        }

        gatt.values[BATTERY_LEVEL_HANDLE] = { 73 };
        gatt.values[REPORT_MAP_HANDLE] = { 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0 };

        config.name = "Battery";
        config.services = services;
        config.service_count = count;
        config.transport = &FAKE_TRANSPORT_API;
        config.transport_context = &gatt;
        device.name = "ble_battery_test_peer";
        device.config = &config;
    }
};

/** Stops a started peer before its storage goes out of scope */
struct PeerGuard {
    Device* device;
    bool started = false;
    ~PeerGuard() {
        if (started) {
            ble_peer_stop_remove(device);
        }
    }
};

int get_capacity(Device* device) {
    PowerSupplyPropertyValue value { -1 };
    CHECK_EQ(power_supply_get_property(device, POWER_SUPPLY_PROP_CAPACITY, &value), ERROR_NONE);
    return value.int_value;
}

} // namespace

TEST_CASE("ble_battery adds a power supply with the battery level of the peer") {
    BatteryPeer peer(false);
    PeerGuard peerGuard { &peer.device };
    REQUIRE_EQ(ble_peer_add_start(&peer.device, nullptr), ERROR_NONE);
    peerGuard.started = true;
    CHECK_EQ(std::string(device_get_driver(&peer.device)->name), "ble_battery");

    Device* battery = nullptr;
    REQUIRE_EQ(device_get_by_name("ble_battery_test_peer_battery", &battery), ERROR_NONE);
    device_put(battery);
    CHECK_EQ(device_get_parent(battery), &peer.device);
    CHECK(device_is_ready(battery));
    CHECK(power_supply_supports_property(battery, POWER_SUPPLY_PROP_CAPACITY));
    CHECK_FALSE(power_supply_supports_property(battery, POWER_SUPPLY_PROP_VOLTAGE));
    CHECK_FALSE(power_supply_powers_system(battery));
    CHECK_EQ(get_capacity(battery), 73);
    CHECK_EQ(peer.gatt.subscribed, std::vector<uint16_t>({ BATTERY_LEVEL_HANDLE }));

    const uint8_t level[] = { 42 };
    ble_peer_notify(&peer.device, BATTERY_LEVEL_HANDLE, level, sizeof(level));
    CHECK_EQ(get_capacity(battery), 42);
    const uint8_t invalid[] = { 200 };
    ble_peer_notify(&peer.device, BATTERY_LEVEL_HANDLE, invalid, sizeof(invalid));
    CHECK_EQ(get_capacity(battery), 100);

    peerGuard.started = false;
    REQUIRE_EQ(ble_peer_stop_remove(&peer.device), ERROR_NONE);
    CHECK_NE(device_get_by_name("ble_battery_test_peer_battery", &battery), ERROR_NONE);
    CHECK(peer.gatt.subscribed.empty());
}

TEST_CASE("ble_battery refuses a peer whose battery level can't be read") {
    BatteryPeer peer(false);
    peer.gatt.values.erase(BATTERY_LEVEL_HANDLE);
    CHECK_NE(ble_peer_add_start(&peer.device, nullptr), ERROR_NONE);
    Device* battery = nullptr;
    CHECK_NE(device_get_by_name("ble_battery_test_peer_battery", &battery), ERROR_NONE);
}

TEST_CASE("ble_battery keeps the peer until the power supply is released") {
    BatteryPeer peer(false);
    PeerGuard peerGuard { &peer.device };
    REQUIRE_EQ(ble_peer_add_start(&peer.device, nullptr), ERROR_NONE);
    peerGuard.started = true;
    Device* battery = nullptr;
    REQUIRE_EQ(device_get_by_name("ble_battery_test_peer_battery", &battery), ERROR_NONE);

    CHECK_NE(ble_peer_stop_remove(&peer.device), ERROR_NONE);
    // The reference keeps the removed power supply valid, but it doesn't answer anymore
    PowerSupplyPropertyValue value;
    CHECK_EQ(power_supply_get_property(battery, POWER_SUPPLY_PROP_CAPACITY, &value), ERROR_INVALID_STATE);
    device_put(battery);
    peerGuard.started = false;
    CHECK_EQ(ble_peer_stop_remove(&peer.device), ERROR_NONE);
}

TEST_CASE("hid_over_gatt adds the power supply of the Battery service next to the HID device") {
    BatteryPeer peer(true);
    PeerGuard peerGuard { &peer.device };
    REQUIRE_EQ(ble_peer_add_start(&peer.device, nullptr), ERROR_NONE);
    peerGuard.started = true;
    CHECK_EQ(std::string(device_get_driver(&peer.device)->name), "hid_over_gatt");

    Device* battery = nullptr;
    REQUIRE_EQ(device_get_by_name("ble_battery_test_peer_battery", &battery), ERROR_NONE);
    device_put(battery);
    CHECK_EQ(device_get_parent(battery), &peer.device);
    CHECK_EQ(get_capacity(battery), 73);
    const uint8_t level[] = { 10 };
    ble_peer_notify(&peer.device, BATTERY_LEVEL_HANDLE, level, sizeof(level));
    CHECK_EQ(get_capacity(battery), 10);

    peerGuard.started = false;
    REQUIRE_EQ(ble_peer_stop_remove(&peer.device), ERROR_NONE);
    CHECK_NE(device_get_by_name("ble_battery_test_peer_battery", &battery), ERROR_NONE);
    CHECK(peer.gatt.subscribed.empty());
}
