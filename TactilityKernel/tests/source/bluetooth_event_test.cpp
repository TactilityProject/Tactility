#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/drivers/bluetooth.h>

#include <memory>

namespace {

/** A subscription as bluetooth_event_subscribe() and a driver set it up */
struct Subscription {
    TaskEventGroup eventGroup {};
    BtEventSubscription sub {};

    Subscription() {
        task_event_group_construct(&eventGroup);
        REQUIRE_EQ(task_event_group_claim_bit(&eventGroup, &sub.bit), ERROR_NONE);
        mutex_construct(&sub.internal.ring_mutex);
        sub.internal.event_group = &eventGroup;
        sub.internal.constructed = true;
    }

    ~Subscription() {
        mutex_destruct(&sub.internal.ring_mutex);
        task_event_group_release_bit(&eventGroup, sub.bit);
        task_event_group_destruct(&eventGroup);
    }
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

TEST_CASE("bluetooth_event_queue keeps the order and signals the subscriber") {
    auto subscription = std::make_unique<Subscription>();
    const BtEvent first = profileState(1);
    const BtEvent second = peerFound(2);
    bluetooth_event_queue(&subscription->sub, &first);
    bluetooth_event_queue(&subscription->sub, &second);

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

TEST_CASE("bluetooth_event_queue drops scan results before state changes when full") {
    auto subscription = std::make_unique<Subscription>();
    const BtEvent state = profileState(0);
    bluetooth_event_queue(&subscription->sub, &state);
    for (uint8_t i = 1; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        const BtEvent found = peerFound(i);
        bluetooth_event_queue(&subscription->sub, &found);
    }

    // A scan result doesn't fit anymore
    const BtEvent late_found = peerFound(100);
    bluetooth_event_queue(&subscription->sub, &late_found);
    // A state change takes the place of the oldest scan result
    const BtEvent late_state = profileState(101);
    bluetooth_event_queue(&subscription->sub, &late_state);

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

TEST_CASE("bluetooth_event_queue drops a state change when the queue holds no scan result") {
    auto subscription = std::make_unique<Subscription>();
    for (uint8_t i = 0; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        const BtEvent state = profileState(i);
        bluetooth_event_queue(&subscription->sub, &state);
    }
    const BtEvent late = profileState(100);
    bluetooth_event_queue(&subscription->sub, &late);

    BtEvent event = {};
    for (uint8_t i = 0; i < BT_EVENT_QUEUE_CAPACITY; i++) {
        REQUIRE_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_NONE);
        CHECK_EQ(event.profile_state.addr[0], i);
    }
    CHECK_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_TIMEOUT);
}

TEST_CASE("bluetooth_event_queue ignores a closed subscription") {
    auto subscription = std::make_unique<Subscription>();
    subscription->sub.internal.closed = true;
    const BtEvent state = profileState(1);
    bluetooth_event_queue(&subscription->sub, &state);
    subscription->sub.internal.closed = false;
    BtEvent event = {};
    CHECK_EQ(bluetooth_event_poll(&subscription->sub, &event), ERROR_TIMEOUT);
}
