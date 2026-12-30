#include "doctest.h"

#include <bluetooth/bluetooth_paired_device.h>
#include <bluetooth/bluetooth_service.h>
#include <bluetooth/private/bluetooth_service.h>

#include <service/manager.h>

#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/bluetooth.h>
#include <tactility/paths.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>

namespace {

const char* TEST_ROOT = "/tmp/tactility_bluetooth_service_test";
const BtAddr PERIPHERAL = { 1, 2, 3, 4, 5, 6 };

/** A radio with one peripheral, that only connects when the test says so */
struct FakeRadio {
    std::atomic<BtRadioState> state { BT_RADIO_STATE_OFF };
    std::atomic<bool> connected { false };
    /** Whether scans find the peripheral */
    std::atomic<bool> inRange { false };
    /** The result of a wait for the peripheral */
    std::atomic<error_t> waitResult { ERROR_NONE };
    std::atomic<bool> waiting { false };
    std::atomic<int> waitCount { 0 };
    std::atomic<int> scanCount { 0 };
    std::atomic<int> connectCount { 0 };
};

FakeRadio radio;

void emitProfileState(Device* device, BtProfileState state) {
    BtEvent event {};
    event.type = BT_EVENT_PROFILE_STATE_CHANGED;
    memcpy(event.profile_state.addr, PERIPHERAL, BT_ADDR_LEN);
    event.profile_state.profile = BT_PROFILE_CENTRAL;
    event.profile_state.state = state;
    bluetooth_event_emit(device, &event);
}

void emitEvent(Device* device, BtEventType type) {
    BtEvent event {};
    event.type = type;
    event.radio_state = radio.state;
    bluetooth_event_emit(device, &event);
}

void setConnected(Device* device, bool connected) {
    radio.connected = connected;
    emitProfileState(device, connected ? BT_PROFILE_STATE_CONNECTED : BT_PROFILE_STATE_IDLE);
}

error_t getRadioState(Device*, BtRadioState* state) {
    *state = radio.state;
    return ERROR_NONE;
}

error_t setRadioEnabled(Device* device, bool enabled) {
    radio.state = enabled ? BT_RADIO_STATE_ON : BT_RADIO_STATE_OFF;
    radio.waiting = false;
    emitEvent(device, BT_EVENT_RADIO_STATE_CHANGED);
    return ERROR_NONE;
}

error_t scanStart(Device* device) {
    radio.scanCount++;
    radio.waiting = false;
    emitEvent(device, BT_EVENT_SCAN_STARTED);
    if (radio.inRange) {
        BtEvent event {};
        event.type = BT_EVENT_PEER_FOUND;
        memcpy(event.peer.addr, PERIPHERAL, BT_ADDR_LEN);
        bluetooth_event_emit(device, &event);
    }
    emitEvent(device, BT_EVENT_SCAN_FINISHED);
    return ERROR_NONE;
}

error_t hostConnect(Device* device, const BtAddr) {
    radio.connectCount++;
    setConnected(device, true);
    return ERROR_NONE;
}

error_t hostDisconnect(Device* device, const BtAddr) {
    if (!radio.connected) {
        return ERROR_NOT_FOUND;
    }
    setConnected(device, false);
    return ERROR_NONE;
}

error_t hostConnectAny(Device*, const BtAddr*, size_t count) {
    radio.waiting = false;
    if (count == 0) {
        return ERROR_NOT_FOUND;
    }
    radio.waitCount++;
    radio.waiting = radio.waitResult == ERROR_NONE;
    return radio.waitResult;
}

error_t getConnectedPeers(Device*, BtAddr* out, size_t* count) {
    *count = radio.connected ? 1 : 0;
    if (radio.connected) {
        memcpy(out[0], PERIPHERAL, BT_ADDR_LEN);
    }
    return ERROR_NONE;
}

const BluetoothApi fakeApi = {
    .get_radio_state = getRadioState,
    .set_radio_enabled = setRadioEnabled,
    .scan_start = scanStart,
    .scan_stop = [](Device*) { return ERROR_NONE; },
    .is_scanning = [](Device*) { return false; },
    .is_peripheral_active = [](Device*) { return false; },
    .pair = nullptr,
    .unpair = nullptr,
    .get_paired_peers = nullptr,
    .host_connect = hostConnect,
    .host_disconnect = hostDisconnect,
    .set_device_name = nullptr,
    .get_device_name = nullptr,
    .set_identity = nullptr,
    .get_identity = nullptr,
    .host_connect_any = hostConnectAny,
    .pair_respond = nullptr,
    .set_pair_agent = nullptr,
    .get_connected_peers = getConnectedPeers,
};

const char* fakeCompatible[] = { "test,bluetooth", nullptr };

Driver fakeDriver = {
    .name = "fake_bluetooth",
    .compatible = fakeCompatible,
    .start_device = [](Device*) { return ERROR_NONE; },
    .stop_device = [](Device*) { return ERROR_NONE; },
    .probe = nullptr,
    .api = &fakeApi,
    .device_type = &BLUETOOTH_TYPE,
    .internal = nullptr,
};

template <typename Predicate>
bool waitUntil(Predicate predicate) {
    for (int i = 0; i < 200; i++) {
        if (predicate()) {
            return true;
        }
        delay_millis(10);
    }
    return predicate();
}

/** Long enough for the service to handle the events that were emitted */
void settle() {
    delay_millis(400);
}

/** The service with a radio that is off and a saved peripheral */
struct Fixture {
    Device device {};

    Fixture() {
        radio.state = BT_RADIO_STATE_OFF;
        radio.connected = false;
        radio.inRange = false;
        radio.waitResult = ERROR_NONE;
        radio.waiting = false;
        radio.waitCount = 0;
        radio.scanCount = 0;
        radio.connectCount = 0;
        std::filesystem::remove_all(TEST_ROOT);
        paths_set_root_path_override(TEST_ROOT);
        BluetoothPairedDevice saved {};
        memcpy(saved.addr, PERIPHERAL, BT_ADDR_LEN);
        saved.auto_connect = true;
        saved.profile = BT_PROFILE_CENTRAL;
        REQUIRE_EQ(bluetooth_paired_device_save(&saved), ERROR_NONE);

        REQUIRE_EQ(driver_construct_add(&fakeDriver), ERROR_NONE);
        device.name = "fake_bluetooth";
        REQUIRE_EQ(device_construct(&device), ERROR_NONE);
        device_set_driver(&device, &fakeDriver);
        REQUIRE_EQ(device_add(&device), ERROR_NONE);
        REQUIRE_EQ(device_start(&device), ERROR_NONE);
        REQUIRE_EQ(service_manager_add(&bluetooth_service_manifest, true), ERROR_NONE);
    }

    ~Fixture() {
        bluetooth_service_set_radio_enabled(false);
        service_manager_stop(bluetooth_service_manifest.id);
        service_manager_remove(bluetooth_service_manifest.id);
        device_stop(&device);
        device_remove(&device);
        device_destruct(&device);
        driver_remove_destruct(&fakeDriver);
        std::filesystem::remove_all(TEST_ROOT);
    }
};

} // namespace

TEST_CASE("a peripheral that the user disconnected isn't connected automatically") {
    auto fixture = std::make_unique<Fixture>();
    REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
    CHECK(waitUntil([] { return radio.waiting.load(); }));

    REQUIRE_EQ(bluetooth_service_connect(PERIPHERAL, BT_PROFILE_CENTRAL), ERROR_NONE);
    settle();
    radio.waiting = false;
    REQUIRE_EQ(bluetooth_service_disconnect(PERIPHERAL, BT_PROFILE_CENTRAL), ERROR_NONE);
    settle();
    CHECK_FALSE(radio.waiting);

    SUBCASE("until the user connects it") {
        REQUIRE_EQ(bluetooth_service_connect(PERIPHERAL, BT_PROFILE_CENTRAL), ERROR_NONE);
        settle();
        CHECK_FALSE(radio.waiting);
        // Out of range
        setConnected(&fixture->device, false);
        CHECK(waitUntil([] { return radio.waiting.load(); }));
    }

    SUBCASE("until the radio restarts") {
        REQUIRE_EQ(bluetooth_service_set_radio_enabled(false), ERROR_NONE);
        settle();
        REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
        CHECK(waitUntil([] { return radio.waiting.load(); }));
    }
}

TEST_CASE("the driver stops waiting for a peripheral that the user disconnects before it connected") {
    auto fixture = std::make_unique<Fixture>();
    REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
    CHECK(waitUntil([] { return radio.waiting.load(); }));
    settle();
    CHECK_EQ(bluetooth_service_disconnect(PERIPHERAL, BT_PROFILE_CENTRAL), ERROR_NOT_FOUND);
    CHECK(waitUntil([] { return !radio.waiting; }));

    // An event from before the radio was on doesn't allow the peripheral to connect again
    BtEvent event {};
    event.type = BT_EVENT_RADIO_STATE_CHANGED;
    event.radio_state = BT_RADIO_STATE_OFF;
    bluetooth_event_emit(&fixture->device, &event);
    emitEvent(&fixture->device, BT_EVENT_RADIO_STATE_CHANGED);
    settle();
    CHECK_FALSE(radio.waiting);
}

TEST_CASE("a saved peripheral with a weak signal is connected when many others are in range") {
    auto fixture = std::make_unique<Fixture>();
    radio.waitResult = ERROR_NOT_SUPPORTED;
    REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
    CHECK(waitUntil([] { return radio.scanCount > 0; }));
    settle();
    BtEvent event {};
    event.type = BT_EVENT_PEER_FOUND;
    memcpy(event.peer.addr, PERIPHERAL, BT_ADDR_LEN);
    event.peer.rssi = -90;
    bluetooth_event_emit(&fixture->device, &event);
    for (uint8_t i = 0; i < 70; i++) {
        event = {};
        event.type = BT_EVENT_PEER_FOUND;
        event.peer.addr[0] = 100 + i;
        event.peer.rssi = -50;
        delay_millis(5);
        bluetooth_event_emit(&fixture->device, &event);
    }
    emitEvent(&fixture->device, BT_EVENT_SCAN_FINISHED);
    CHECK(waitUntil([] { return radio.connected.load(); }));
}

TEST_CASE("a peripheral that the driver doesn't wait for yet isn't connected after a scan") {
    auto fixture = std::make_unique<Fixture>();
    radio.waitResult = ERROR_NOT_FOUND;
    radio.inRange = true;
    REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
    CHECK(waitUntil([] { return radio.scanCount > 0 && radio.waitCount > 1; }));
    settle();
    CHECK_EQ(radio.connectCount, 0);
}

TEST_CASE("scans find the peripherals of a driver that can't wait for them") {
    auto fixture = std::make_unique<Fixture>();
    radio.waitResult = ERROR_NOT_SUPPORTED;

    SUBCASE("in range") {
        radio.inRange = true;
        REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
        CHECK(waitUntil([] { return radio.connected.load(); }));
    }

    SUBCASE("out of range, without scanning continuously") {
        REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
        CHECK(waitUntil([] { return radio.scanCount > 0; }));
        settle();
        CHECK_LE(radio.scanCount, 2);
    }
}

TEST_CASE("the list of found peers is limited to the nearest ones") {
    auto fixture = std::make_unique<Fixture>();
    REQUIRE_EQ(bluetooth_service_set_radio_enabled(true), ERROR_NONE);
    CHECK(waitUntil([] { return radio.waiting.load(); }));
    for (uint8_t i = 0; i < 80; i++) {
        BtEvent event {};
        event.type = BT_EVENT_PEER_FOUND;
        event.peer.addr[0] = i;
        event.peer.rssi = static_cast<int8_t>(-100 + i);
        bluetooth_event_emit(&fixture->device, &event);
        delay_millis(5);
    }
    settle();
    struct Found {
        int count = 0;
        int weakest = 0;
    } found;
    bluetooth_service_for_each_scan_result(&found, [](const BluetoothPeer* peer, void* context) {
        auto& found = *static_cast<Found*>(context);
        found.count++;
        found.weakest = std::min<int>(found.weakest, peer->rssi);
        return true;
    });
    CHECK_EQ(found.count, 64);
    CHECK_EQ(found.weakest, -84);
}
