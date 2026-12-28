#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/drivers/hid.h>
#include <tactility/drivers/power_supply.h>

#include <cstring>
#include <memory>
#include <vector>

extern "C" Driver mock_bluetooth_driver;

namespace {

const BtAddr KEYBOARD = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
const BtAddr SPEAKER = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x03 };

/** A started mock Bluetooth device with the radio on and a subscriber */
struct MockRadio {
    Device device {};
    TaskEventGroup eventGroup {};
    EventSubscription* subscription = nullptr;
    EventSubscription* peerSubscription = nullptr;

    MockRadio() {
        REQUIRE_EQ(driver_construct_add(&mock_bluetooth_driver), ERROR_NONE);
        device.name = "mock_bluetooth_test";
        REQUIRE_EQ(device_construct(&device), ERROR_NONE);
        device_set_driver(&device, &mock_bluetooth_driver);
        REQUIRE_EQ(device_add(&device), ERROR_NONE);
        REQUIRE_EQ(device_start(&device), ERROR_NONE);
        task_event_group_construct(&eventGroup);
        REQUIRE_EQ(event_subscribe_queue(bluetooth_event_channel(), &device, &eventGroup, BT_EVENT_QUEUE_CAPACITY, &subscription), ERROR_NONE);
        REQUIRE_EQ(event_subscribe_queue(bluetooth_peer_found_event_channel(), &device, &eventGroup, BT_EVENT_QUEUE_CAPACITY, &peerSubscription), ERROR_NONE);
        REQUIRE_EQ(bluetooth_set_radio_enabled(&device, true), ERROR_NONE);
        drain();
    }

    ~MockRadio() {
        bluetooth_set_radio_enabled(&device, false);
        event_unsubscribe(subscription);
        event_unsubscribe(peerSubscription);
        task_event_group_destruct(&eventGroup);
        device_stop(&device);
        device_remove(&device);
        device_destruct(&device);
        driver_remove_destruct(&mock_bluetooth_driver);
    }

    std::vector<BtEvent> drain() {
        std::vector<BtEvent> events;
        BtEvent event {};
        while (event_poll(subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            events.push_back(event);
        }
        return events;
    }
};

bool hasProfileState(const std::vector<BtEvent>& events, const BtAddr addr, BtProfileState state) {
    for (const auto& event : events) {
        if (event.type == BT_EVENT_PROFILE_STATE_CHANGED && event.profile_state.state == state &&
            memcmp(event.profile_state.addr, addr, BT_ADDR_LEN) == 0) {
            return true;
        }
    }
    return false;
}

bool deviceExists(const char* name) {
    Device* device = nullptr;
    if (device_get_by_name(name, &device) != ERROR_NONE) {
        return false;
    }
    device_put(device);
    return true;
}

} // namespace

TEST_CASE("mock bluetooth scan results carry the advertised service and appearance") {
    auto radio = std::make_unique<MockRadio>();
    REQUIRE_EQ(bluetooth_scan_start(&radio->device), ERROR_NONE);
    bool found_keyboard = false;
    BtPeerRecord peer;
    while (event_poll(radio->peerSubscription, nullptr, &peer, sizeof(peer), nullptr) == ERROR_NONE) {
        if (memcmp(peer.addr, KEYBOARD, BT_ADDR_LEN) == 0) {
            found_keyboard = true;
            REQUIRE_EQ(peer.service_uuid_count, 1);
            uint16_t service = 0;
            CHECK(ble_uuid_to_16(&peer.service_uuids[0], &service));
            CHECK_EQ(service, 0x1812);
            CHECK_EQ(peer.appearance, 0x03C1);
            CHECK(ble_peer_is_supported(peer.service_uuids, peer.service_uuid_count));
        }
    }
    CHECK(found_keyboard);
}

TEST_CASE("mock bluetooth binds a connected peer to the driver of its services") {
    auto radio = std::make_unique<MockRadio>();
    REQUIRE_EQ(bluetooth_host_connect(&radio->device, KEYBOARD), ERROR_NONE);
    CHECK(hasProfileState(radio->drain(), KEYBOARD, BT_PROFILE_STATE_CONNECTED));

    Device* peer = nullptr;
    REQUIRE_EQ(device_get_by_name("mock_ble_peer0", &peer), ERROR_NONE);
    CHECK(ble_peer_is_connected(peer));
    int8_t rssi = 0;
    CHECK_EQ(ble_peer_get_rssi(peer, &rssi), ERROR_NONE);
    CHECK_EQ(rssi, -45);
    device_put(peer);

    // HID over GATT read the report map and added a keyboard
    Device* hid = nullptr;
    REQUIRE_EQ(device_get_by_name("mock_ble_peer0_hid", &hid), ERROR_NONE);
    HidInfo info {};
    CHECK_EQ(hid_get_info(hid, &info), ERROR_NONE);
    CHECK_EQ(info.bus, HID_BUS_BLUETOOTH);
    device_put(hid);

    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, KEYBOARD), ERROR_NONE);
    CHECK(hasProfileState(radio->drain(), KEYBOARD, BT_PROFILE_STATE_IDLE));
    CHECK_FALSE(deviceExists("mock_ble_peer0"));
    CHECK_FALSE(deviceExists("mock_ble_peer0_hid"));
}

TEST_CASE("a mock peer device that is still referenced stays disconnected after a reconnect") {
    auto radio = std::make_unique<MockRadio>();
    REQUIRE_EQ(bluetooth_host_connect(&radio->device, SPEAKER), ERROR_NONE);
    Device* old_peer = nullptr;
    REQUIRE_EQ(device_get_by_name("mock_ble_peer2", &old_peer), ERROR_NONE);
    CHECK(ble_peer_is_connected(old_peer));
    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, SPEAKER), ERROR_NONE);
    REQUIRE_EQ(bluetooth_host_connect(&radio->device, SPEAKER), ERROR_NONE);

    Device* new_peer = nullptr;
    REQUIRE_EQ(device_get_by_name("mock_ble_peer2", &new_peer), ERROR_NONE);
    CHECK_NE(new_peer, old_peer);
    CHECK_FALSE(ble_peer_is_connected(old_peer));
    CHECK_EQ(ble_peer_disconnect(old_peer), ERROR_INVALID_STATE);
    CHECK(ble_peer_is_connected(new_peer));
    device_put(new_peer);
    device_put(old_peer);
    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, SPEAKER), ERROR_NONE);
}

TEST_CASE("mock bluetooth adds the battery of a peer with only the Battery service") {
    auto radio = std::make_unique<MockRadio>();
    REQUIRE_EQ(bluetooth_host_connect(&radio->device, SPEAKER), ERROR_NONE);
    CHECK(hasProfileState(radio->drain(), SPEAKER, BT_PROFILE_STATE_CONNECTED));

    Device* battery = nullptr;
    REQUIRE_EQ(device_get_by_name("mock_ble_peer2_battery", &battery), ERROR_NONE);
    PowerSupplyPropertyValue level { 0 };
    CHECK_EQ(power_supply_get_property(battery, POWER_SUPPLY_PROP_CAPACITY, &level), ERROR_NONE);
    CHECK_EQ(level.int_value, 80);
    device_put(battery);

    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, SPEAKER), ERROR_NONE);
    CHECK_FALSE(deviceExists("mock_ble_peer2"));
    CHECK_FALSE(deviceExists("mock_ble_peer2_battery"));
}

TEST_CASE("mock bluetooth lists the peers that are connected as central") {
    auto radio = std::make_unique<MockRadio>();
    BtAddr peers[3] {};
    size_t count = 3;
    REQUIRE_EQ(bluetooth_get_connected_peers(&radio->device, peers, &count), ERROR_NONE);
    CHECK_EQ(count, 0);

    REQUIRE_EQ(bluetooth_host_connect(&radio->device, KEYBOARD), ERROR_NONE);
    REQUIRE_EQ(bluetooth_host_connect(&radio->device, SPEAKER), ERROR_NONE);
    count = 3;
    REQUIRE_EQ(bluetooth_get_connected_peers(&radio->device, peers, &count), ERROR_NONE);
    REQUIRE_EQ(count, 2);
    CHECK_EQ(memcmp(peers[0], KEYBOARD, BT_ADDR_LEN), 0);
    CHECK_EQ(memcmp(peers[1], SPEAKER, BT_ADDR_LEN), 0);

    // The count is limited to the capacity
    count = 1;
    REQUIRE_EQ(bluetooth_get_connected_peers(&radio->device, peers, &count), ERROR_NONE);
    CHECK_EQ(count, 1);

    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, KEYBOARD), ERROR_NONE);
    count = 3;
    REQUIRE_EQ(bluetooth_get_connected_peers(&radio->device, peers, &count), ERROR_NONE);
    REQUIRE_EQ(count, 1);
    CHECK_EQ(memcmp(peers[0], SPEAKER, BT_ADDR_LEN), 0);
    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, SPEAKER), ERROR_NONE);
}

TEST_CASE("mock bluetooth connects a peer without a scan") {
    auto radio = std::make_unique<MockRadio>();
    const BtAddr addrs[] = { { SPEAKER[0], SPEAKER[1], SPEAKER[2], SPEAKER[3], SPEAKER[4], SPEAKER[5] },
                             { KEYBOARD[0], KEYBOARD[1], KEYBOARD[2], KEYBOARD[3], KEYBOARD[4], KEYBOARD[5] } };
    REQUIRE_EQ(bluetooth_host_connect_any(&radio->device, addrs, 2), ERROR_NONE);
    CHECK(hasProfileState(radio->drain(), SPEAKER, BT_PROFILE_STATE_CONNECTED));
    REQUIRE_EQ(bluetooth_host_connect_any(&radio->device, addrs, 2), ERROR_NONE);
    CHECK(hasProfileState(radio->drain(), KEYBOARD, BT_PROFILE_STATE_CONNECTED));

    // Both are connected
    CHECK_EQ(bluetooth_host_connect_any(&radio->device, addrs, 2), ERROR_NOT_FOUND);
    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, KEYBOARD), ERROR_NONE);
    REQUIRE_EQ(bluetooth_host_disconnect(&radio->device, SPEAKER), ERROR_NONE);
}

TEST_CASE("mock bluetooth removes peer devices when the radio turns off") {
    auto radio = std::make_unique<MockRadio>();
    REQUIRE_EQ(bluetooth_host_connect(&radio->device, KEYBOARD), ERROR_NONE);
    REQUIRE(deviceExists("mock_ble_peer0"));
    REQUIRE_EQ(bluetooth_set_radio_enabled(&radio->device, false), ERROR_NONE);
    CHECK_FALSE(deviceExists("mock_ble_peer0"));
    CHECK_EQ(bluetooth_pair_respond(&radio->device, KEYBOARD, true, 0), ERROR_NOT_SUPPORTED);
}

TEST_CASE("mock bluetooth reports accepted radio requests to callbacks until they are removed") {
    auto radio = std::make_unique<MockRadio>();
    struct Requests {
        int on = 0;
        int off = 0;
    } requests;
    const BtRadioRequestCallback callback = [](Device*, bool enabled, void* context) {
        auto* counted = static_cast<Requests*>(context);
        (enabled ? counted->on : counted->off)++;
    };
    REQUIRE_EQ(bluetooth_radio_request_callback_add(callback, &requests), ERROR_NONE);

    REQUIRE_EQ(bluetooth_set_radio_enabled(&radio->device, false), ERROR_NONE);
    REQUIRE_EQ(bluetooth_set_radio_enabled(&radio->device, true), ERROR_NONE);
    CHECK_EQ(requests.off, 1);
    CHECK_EQ(requests.on, 1);

    CHECK_EQ(bluetooth_radio_request_callback_remove(callback, &requests), ERROR_NONE);
    CHECK_EQ(bluetooth_radio_request_callback_remove(callback, &requests), ERROR_NOT_FOUND);
    REQUIRE_EQ(bluetooth_set_radio_enabled(&radio->device, false), ERROR_NONE);
    CHECK_EQ(requests.off, 1);
}
