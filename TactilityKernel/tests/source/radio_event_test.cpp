#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/drivers/radio.h>

#include <cstring>

// The deprecated functions are tested too
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

TEST_CASE("radio channels deliver the events of a radio with the time they were emitted") {
    Device radio {};
    Device other {};
    TaskEventGroup group;
    task_event_group_construct(&group);
    EventSubscription* states = nullptr;
    EventSubscription* received = nullptr;
    EventSubscription* transmissions = nullptr;
    REQUIRE_EQ(event_subscribe_queue(radio_state_event_channel(), &radio, &group, RADIO_STATE_EVENT_QUEUE_CAPACITY, &states), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_queue(radio_rx_event_channel(), &radio, &group, RADIO_RX_EVENT_QUEUE_CAPACITY, &received), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_queue(radio_tx_event_channel(), &radio, &group, RADIO_TX_EVENT_QUEUE_CAPACITY, &transmissions), ERROR_NONE);

    radio_state_event_emit(&other, RADIO_STATE_OFF);
    radio_state_event_emit(&radio, RADIO_STATE_ON);
    const uint8_t packet[] = { 1, 2, 3 };
    radio_rx_event_emit(&radio, packet, sizeof(packet), -50.0f, 7.0f);
    radio_tx_event_emit(&radio, 42, RADIO_TRANSMISSION_STATE_TRANSMITTED);

    RadioStateEvent state {};
    REQUIRE_EQ(event_poll(states, nullptr, &state, sizeof(state), nullptr), ERROR_NONE);
    CHECK_EQ(state.state, RADIO_STATE_ON);
    CHECK_NE(state.timestamp, 0);
    CHECK_EQ(event_poll(states, nullptr, &state, sizeof(state), nullptr), ERROR_TIMEOUT);

    RadioRxEvent rx {};
    REQUIRE_EQ(event_poll(received, nullptr, &rx, sizeof(rx), nullptr), ERROR_NONE);
    REQUIRE_EQ(rx.length, sizeof(packet));
    CHECK_EQ(memcmp(rx.data, packet, sizeof(packet)), 0);
    CHECK_EQ(rx.rssi, -50.0f);
    CHECK_EQ(rx.snr, 7.0f);
    CHECK_NE(rx.timestamp, 0);

    RadioTxEvent tx {};
    REQUIRE_EQ(event_poll(transmissions, nullptr, &tx, sizeof(tx), nullptr), ERROR_NONE);
    CHECK_EQ(tx.id, 42);
    CHECK_EQ(tx.state, RADIO_TRANSMISSION_STATE_TRANSMITTED);
    CHECK_NE(tx.timestamp, 0);

    event_unsubscribe(transmissions);
    event_unsubscribe(received);
    event_unsubscribe(states);
    task_event_group_destruct(&group);
}

TEST_CASE("the deprecated radio subscriptions get the events of their channel") {
    Device radio {};
    TaskEventGroup group;
    task_event_group_construct(&group);
    RadioStateEventSubscription states {};
    RadioRxEventSubscription received {};
    RadioTxEventSubscription transmissions {};
    REQUIRE_EQ(radio_state_event_subscribe(&states, &group, &radio), ERROR_NONE);
    CHECK_EQ(radio_state_event_subscribe(&states, &group, &radio), ERROR_INVALID_STATE);
    REQUIRE_EQ(radio_rx_event_subscribe(&received, &group, &radio), ERROR_NONE);
    REQUIRE_EQ(radio_tx_event_subscribe(&transmissions, &group, &radio), ERROR_NONE);

    const uint8_t packet[] = { 9 };
    radio_rx_event_emit(&radio, packet, sizeof(packet), 0.0f, 0.0f);
    uint32_t flags = 0;
    REQUIRE_EQ(task_event_group_wait_any(&group, &flags, 0), ERROR_NONE);
    CHECK_EQ(flags, received.bit);
    radio_state_event_emit(&radio, RADIO_STATE_ON);
    radio_tx_event_emit(&radio, 5, RADIO_TRANSMISSION_STATE_QUEUED);

    RadioStateEvent state {};
    CHECK_EQ(radio_state_event_poll(&states, &state), ERROR_NONE);
    CHECK_EQ(state.state, RADIO_STATE_ON);
    RadioRxEvent rx {};
    CHECK_EQ(radio_rx_event_poll(&received, &rx), ERROR_NONE);
    CHECK_EQ(rx.data[0], 9);
    CHECK_EQ(radio_rx_event_poll(&received, &rx), ERROR_TIMEOUT);
    RadioTxEvent tx {};
    CHECK_EQ(radio_tx_event_poll(&transmissions, &tx), ERROR_NONE);
    CHECK_EQ(tx.id, 5);

    CHECK_EQ(radio_state_event_unsubscribe(&states), ERROR_NONE);
    CHECK_EQ(radio_state_event_unsubscribe(&states), ERROR_NOT_FOUND);
    CHECK_EQ(radio_rx_event_unsubscribe(&received), ERROR_NONE);
    CHECK_EQ(radio_tx_event_unsubscribe(&transmissions), ERROR_NONE);
    task_event_group_destruct(&group);
}
