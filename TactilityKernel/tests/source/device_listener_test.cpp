#include "doctest.h"

#include <vector>

#include <tactility/device_listener.h>

// The deprecated functions stay tested until they are removed
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

static void emit(Device* device, DeviceEvent event) {
    const DeviceEventInfo info = { .device = device, .event = event };
    CHECK_EQ(event_emit(device_event_channel(), device, &info, sizeof(info)), ERROR_NONE);
}

static std::vector<std::pair<void*, DeviceEvent>> calls_a;
static std::vector<std::pair<void*, DeviceEvent>> calls_b;

static void listener_a(Device* dev, DeviceEvent event, void* context) {
    calls_a.push_back({ context, event });
}

static void listener_b(Device* dev, DeviceEvent event, void* context) {
    calls_b.push_back({ context, event });
}

static void reset_calls() {
    calls_a.clear();
    calls_b.clear();
}

TEST_CASE("a device event invokes every registered listener with its own context") {
    reset_calls();
    int context_a = 1;
    int context_b = 2;

    device_listener_add(listener_a, &context_a);
    device_listener_add(listener_b, &context_b);

    auto* fake_device = reinterpret_cast<Device*>(0x1000);
    emit(fake_device, DEVICE_EVENT_STARTED);

    CHECK_EQ(calls_a.size(), 1);
    CHECK_EQ(calls_a[0].first, &context_a);
    CHECK_EQ(calls_a[0].second, DEVICE_EVENT_STARTED);

    CHECK_EQ(calls_b.size(), 1);
    CHECK_EQ(calls_b[0].first, &context_b);
    CHECK_EQ(calls_b[0].second, DEVICE_EVENT_STARTED);

    device_listener_remove(listener_a, &context_a);
    device_listener_remove(listener_b, &context_b);
}

TEST_CASE("device_listener_remove stops further notifications for that callback only") {
    reset_calls();
    int context_a = 1;
    int context_b = 2;

    device_listener_add(listener_a, &context_a);
    device_listener_add(listener_b, &context_b);

    device_listener_remove(listener_a, &context_a);

    auto* fake_device = reinterpret_cast<Device*>(0x1000);
    emit(fake_device, DEVICE_EVENT_STOPPED);

    CHECK_EQ(calls_a.size(), 0);
    REQUIRE_EQ(calls_b.size(), 1);
    CHECK_EQ(calls_b[0].second, DEVICE_EVENT_STOPPED);

    device_listener_remove(listener_b, &context_b);
}

TEST_CASE("device_listener_remove on an unregistered callback is a no-op") {
    reset_calls();
    int context_b = 2;
    device_listener_add(listener_b, &context_b);

    // listener_a was never added, so removing it must not disturb listener_b.
    device_listener_remove(listener_a, &context_b);

    auto* fake_device = reinterpret_cast<Device*>(0x1000);
    emit(fake_device, DEVICE_EVENT_STARTED);

    CHECK_EQ(calls_b.size(), 1);

    device_listener_remove(listener_b, &context_b);
}

TEST_CASE("device_listener_remove matches on context, not just callback") {
    reset_calls();
    int context_a = 1;
    int context_b = 2;

    // Same callback registered twice for two different "instances".
    device_listener_add(listener_a, &context_a);
    device_listener_add(listener_a, &context_b);

    // Removing the first instance must not remove the second.
    device_listener_remove(listener_a, &context_a);

    auto* fake_device = reinterpret_cast<Device*>(0x1000);
    emit(fake_device, DEVICE_EVENT_STARTED);

    CHECK_EQ(calls_a.size(), 1);
    CHECK_EQ(calls_a[0].first, &context_b);

    device_listener_remove(listener_a, &context_b);
}

static bool reentrant_add_triggered = false;

static void reentrant_listener(Device* dev, DeviceEvent event, void* context) {
    calls_a.push_back({ context, event });
    if (!reentrant_add_triggered) {
        reentrant_add_triggered = true;
        // Adding a listener from within a notification must not deadlock: notify() takes a
        // snapshot of the listener list under the lock, then invokes callbacks after unlocking.
        device_listener_add(listener_b, context);
    }
}

TEST_CASE("a device event is safe when a listener adds another listener during notification") {
    reset_calls();
    reentrant_add_triggered = false;
    int context_a = 1;

    device_listener_add(reentrant_listener, &context_a);

    auto* fake_device = reinterpret_cast<Device*>(0x1000);
    emit(fake_device, DEVICE_EVENT_STARTED);

    // The listener added during this round of notification was not part of the snapshot,
    // so it should not have been invoked yet.
    CHECK_EQ(calls_a.size(), 1);
    CHECK_EQ(calls_b.size(), 0);

    // A second round picks up the newly-added listener.
    emit(fake_device, DEVICE_EVENT_STOPPED);
    CHECK_EQ(calls_a.size(), 2);
    CHECK_EQ(calls_b.size(), 1);

    device_listener_remove(reentrant_listener, &context_a);
    device_listener_remove(listener_b, &context_a);
}

static void self_removing_listener(Device*, DeviceEvent, void* context) {
    calls_a.push_back({ context, DEVICE_EVENT_STARTED });
    device_listener_remove(self_removing_listener, context);
}

TEST_CASE("a listener can remove itself during its callback") {
    reset_calls();
    int context = 1;
    device_listener_add(self_removing_listener, &context);
    auto* fake_device = reinterpret_cast<Device*>(0x1);
    emit(fake_device, DEVICE_EVENT_STARTED);
    emit(fake_device, DEVICE_EVENT_STARTED);
    CHECK_EQ(calls_a.size(), 1);
}
