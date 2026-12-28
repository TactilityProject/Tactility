#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/bluetooth.h>

#include <memory>

// The deprecated functions are tested too
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

namespace {

const BluetoothApi API {};

Driver test_driver = {
    .name = "bluetooth_event_test",
    .compatible = (const char*[]) { "test,bluetooth-event", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &API,
    .device_type = &BLUETOOTH_TYPE,
    .internal = nullptr,
};

/** A started Bluetooth device */
struct Radio {
    Device device {};
    TaskEventGroup eventGroup {};

    Radio() {
        REQUIRE_EQ(driver_construct_add(&test_driver), ERROR_NONE);
        device.name = "bluetooth_event_test";
        REQUIRE_EQ(device_construct(&device), ERROR_NONE);
        device_set_driver(&device, &test_driver);
        REQUIRE_EQ(device_add(&device), ERROR_NONE);
        REQUIRE_EQ(device_start(&device), ERROR_NONE);
        task_event_group_construct(&eventGroup);
    }

    ~Radio() {
        task_event_group_destruct(&eventGroup);
        device_stop(&device);
        device_remove(&device);
        device_destruct(&device);
        driver_remove_destruct(&test_driver);
    }
};

/** A subscription with the deprecated functions */
struct Subscription : Radio {
    BtEventSubscription sub {};

    Subscription() { REQUIRE_EQ(bluetooth_event_subscribe(&device, &sub, &eventGroup), ERROR_NONE); }
    ~Subscription() { bluetooth_event_unsubscribe(&device, &sub); }
};

BtEvent peerFound(uint8_t id) {
    BtEvent event = {};
    event.type = BT_EVENT_PEER_FOUND;
    event.peer.addr[0] = id;
    return event;
}

BtEvent profileState(uint8_t id) {
    BtEvent event = {};
    event.type = BT_EVENT_PROFILE_STATE_CHANGED;
    event.profile_state.addr[0] = id;
    event.profile_state.state = BT_PROFILE_STATE_CONNECTED;
    return event;
}

} // namespace

TEST_CASE("a bluetooth subscription keeps the order and signals the subscriber") {
    auto subscription = std::make_unique<Subscription>();
    const BtEvent first = profileState(1);
    const BtEvent second = peerFound(2);
    bluetooth_event_emit(&subscription->device, &first);
    bluetooth_event_emit(&subscription->device, &second);

    uint32_t flags = 0;
    REQUIRE_EQ(task_event_group_wait_any(&subscription->eventGroup, &flags, 0), ERROR_NONE);
    CHECK_NE(flags & subscription->sub.bit, 0);

    BtEvent event = {};
    REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, BT_EVENT_PROFILE_STATE_CHANGED);
    REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, BT_EVENT_PEER_FOUND);
    CHECK_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_TIMEOUT);
}

TEST_CASE("a bluetooth subscription drops scan results before state changes when full") {
    auto subscription = std::make_unique<Subscription>();
    const BtEvent state = profileState(0);
    bluetooth_event_emit(&subscription->device, &state);
    for (uint8_t i = 1; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        const BtEvent found = peerFound(i);
        bluetooth_event_emit(&subscription->device, &found);
    }

    // A scan result doesn't fit anymore
    const BtEvent late_found = peerFound(100);
    bluetooth_event_emit(&subscription->device, &late_found);
    // A state change takes the place of the oldest scan result
    const BtEvent late_state = profileState(101);
    bluetooth_event_emit(&subscription->device, &late_state);

    BtEvent event = {};
    REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, BT_EVENT_PROFILE_STATE_CHANGED);
    CHECK_EQ(event.profile_state.addr[0], 0);
    for (uint8_t i = 2; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
        CHECK_EQ(event.type, BT_EVENT_PEER_FOUND);
        CHECK_EQ(event.peer.addr[0], i);
    }
    REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, BT_EVENT_PROFILE_STATE_CHANGED);
    CHECK_EQ(event.profile_state.addr[0], 101);
    CHECK_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_TIMEOUT);
}

TEST_CASE("a bluetooth subscription drops a state change when the queue holds no scan result") {
    auto subscription = std::make_unique<Subscription>();
    for (uint8_t i = 0; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        const BtEvent state = profileState(i);
        bluetooth_event_emit(&subscription->device, &state);
    }
    const BtEvent late = profileState(100);
    bluetooth_event_emit(&subscription->device, &late);

    BtEvent event = {};
    for (uint8_t i = 0; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
        CHECK_EQ(event.profile_state.addr[0], i);
    }
    CHECK_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_TIMEOUT);
}

TEST_CASE("a bluetooth subscription can only be subscribed once") {
    auto subscription = std::make_unique<Subscription>();
    CHECK_EQ(bluetooth_event_subscribe(&subscription->device, &subscription->sub, &subscription->eventGroup), ERROR_INVALID_STATE);
    CHECK_EQ(bluetooth_event_unsubscribe(&subscription->device, &subscription->sub), ERROR_NONE);
    CHECK_EQ(bluetooth_event_unsubscribe(&subscription->device, &subscription->sub), ERROR_NOT_FOUND);
    const BtEvent state = profileState(1);
    bluetooth_event_emit(&subscription->device, &state);
    BtEvent event;
    CHECK_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_TIMEOUT);
}

TEST_CASE("bluetooth scan results have their own channel, so they don't push out other events") {
    auto radio = std::make_unique<Radio>();
    EventSubscription* events = nullptr;
    EventSubscription* peers = nullptr;
    REQUIRE_EQ(event_subscribe_queue(bluetooth_event_channel(), &radio->device, &radio->eventGroup, BT_EVENT_QUEUE_CAPACITY, &events), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_queue(bluetooth_peer_found_event_channel(), &radio->device, &radio->eventGroup, 2, &peers), ERROR_NONE);

    const BtEvent state = profileState(1);
    bluetooth_event_emit(&radio->device, &state);
    for (uint8_t i = 0; i < 2 * BT_EVENT_QUEUE_CAPACITY; i++) {
        const BtEvent found = peerFound(i);
        bluetooth_event_emit(&radio->device, &found);
    }

    BtEvent event;
    REQUIRE_EQ(event_poll(events, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.type, BT_EVENT_PROFILE_STATE_CHANGED);
    CHECK_EQ(event.profile_state.addr[0], 1);
    CHECK_EQ(event_poll(events, nullptr, &event, sizeof(event), nullptr), ERROR_TIMEOUT);
    BtPeerRecord peer;
    REQUIRE_EQ(event_poll(peers, nullptr, &peer, sizeof(peer), nullptr), ERROR_NONE);
    CHECK_EQ(peer.addr[0], 2 * BT_EVENT_QUEUE_CAPACITY - 2);
    REQUIRE_EQ(event_poll(peers, nullptr, &peer, sizeof(peer), nullptr), ERROR_NONE);
    CHECK_EQ(peer.addr[0], 2 * BT_EVENT_QUEUE_CAPACITY - 1);

    event_unsubscribe(peers);
    event_unsubscribe(events);
}
