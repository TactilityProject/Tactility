#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/event.h>

#include <atomic>

namespace {

struct Counter {
    std::atomic<int> calls { 0 };
    std::atomic<int> last { 0 };
};

void count_event(const void*, const void* data, size_t size, void* context) {
    auto* counter = static_cast<Counter*>(context);
    if (size == sizeof(int)) {
        counter->last = *static_cast<const int*>(data);
    }
    counter->calls++;
}

} // namespace

TEST_CASE("event callbacks get the events of their source") {
    static EventChannel channel = { .name = "test_sources", .max_size = sizeof(int), .internal = nullptr };
    static int source_a;
    static int source_b;
    Counter all;
    Counter only_a;
    EventSubscription* all_sub = nullptr;
    EventSubscription* a_sub = nullptr;
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, count_event, &all, &all_sub), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_callback(&channel, &source_a, count_event, &only_a, &a_sub), ERROR_NONE);

    const int one = 1;
    const int two = 2;
    CHECK_EQ(event_emit(&channel, &source_a, &one, sizeof(one)), ERROR_NONE);
    CHECK_EQ(event_emit(&channel, &source_b, &two, sizeof(two)), ERROR_NONE);
    CHECK_EQ(all.calls.load(), 2);
    CHECK_EQ(all.last.load(), 2);
    CHECK_EQ(only_a.calls.load(), 1);
    CHECK_EQ(only_a.last.load(), 1);

    const int64_t too_large = 0;
    CHECK_EQ(event_emit(&channel, nullptr, &too_large, sizeof(too_large)), ERROR_INVALID_ARGUMENT);

    CHECK_EQ(event_unsubscribe(all_sub), ERROR_NONE);
    CHECK_EQ(event_unsubscribe(a_sub), ERROR_NONE);
    CHECK_EQ(event_emit(&channel, &source_a, &one, sizeof(one)), ERROR_NONE);
    CHECK_EQ(all.calls.load(), 2);
}

TEST_CASE("event queues keep the events in order and drop the oldest when full") {
    static EventChannel channel = { .name = "test_queue", .max_size = sizeof(int), .internal = nullptr };
    static int source;
    TaskEventGroup group;
    task_event_group_construct(&group);
    EventSubscription* sub = nullptr;
    REQUIRE_EQ(event_subscribe_queue(&channel, nullptr, &group, 3, &sub), ERROR_NONE);
    CHECK_NE(event_subscription_get_bit(sub), 0u);

    for (int i = 1; i <= 4; i++) {
        CHECK_EQ(event_emit(&channel, &source, &i, sizeof(i)), ERROR_NONE);
    }
    CHECK_EQ(task_event_group_wait(&group, event_subscription_get_bit(sub), false, nullptr, 0), ERROR_NONE);
    CHECK(event_take_lost(sub));
    CHECK_FALSE(event_take_lost(sub));

    for (int expected = 2; expected <= 4; expected++) {
        int value = 0;
        const void* from = nullptr;
        size_t size = 0;
        CHECK_EQ(event_poll(sub, &from, &value, sizeof(value), &size), ERROR_NONE);
        CHECK_EQ(value, expected);
        CHECK_EQ(from, &source);
        CHECK_EQ(size, sizeof(int));
    }
    int value = 0;
    CHECK_EQ(event_poll(sub, nullptr, &value, sizeof(value), nullptr), ERROR_TIMEOUT);

    CHECK_EQ(event_emit(&channel, nullptr, &value, sizeof(value)), ERROR_NONE);
    uint8_t small = 0;
    CHECK_EQ(event_poll(sub, nullptr, &small, sizeof(small), nullptr), ERROR_BUFFER_OVERFLOW);
    CHECK_EQ(event_poll(sub, nullptr, &value, sizeof(value), nullptr), ERROR_NONE);

    CHECK_EQ(event_unsubscribe(sub), ERROR_NONE);
    task_event_group_destruct(&group);
}

TEST_CASE("an event queue with a depth of 1 keeps the latest event") {
    static EventChannel channel = { .name = "test_latest", .max_size = sizeof(int), .internal = nullptr };
    TaskEventGroup group;
    task_event_group_construct(&group);
    EventSubscription* sub = nullptr;
    REQUIRE_EQ(event_subscribe_queue(&channel, nullptr, &group, 1, &sub), ERROR_NONE);
    for (int i = 1; i <= 3; i++) {
        CHECK_EQ(event_emit(&channel, nullptr, &i, sizeof(i)), ERROR_NONE);
    }
    int value = 0;
    CHECK_EQ(event_poll(sub, nullptr, &value, sizeof(value), nullptr), ERROR_NONE);
    CHECK_EQ(value, 3);
    CHECK_EQ(event_poll(sub, nullptr, &value, sizeof(value), nullptr), ERROR_TIMEOUT);
    CHECK_EQ(event_unsubscribe(sub), ERROR_NONE);
    task_event_group_destruct(&group);
}

namespace {

struct SelfRemoving {
    EventSubscription* subscription = nullptr;
    int calls = 0;
};

void remove_self(const void*, const void*, size_t, void* context) {
    auto* self = static_cast<SelfRemoving*>(context);
    self->calls++;
    CHECK_EQ(event_unsubscribe(self->subscription), ERROR_NONE);
}

} // namespace

TEST_CASE("a callback can unsubscribe itself") {
    static EventChannel channel = { .name = "test_self", .max_size = 0, .internal = nullptr };
    SelfRemoving self;
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, remove_self, &self, &self.subscription), ERROR_NONE);
    CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
    CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
    CHECK_EQ(self.calls, 1);
}

namespace {

std::atomic<bool> slow_entered { false };
std::atomic<bool> slow_release { false };
std::atomic<bool> slow_returned { false };

void slow_callback(const void*, const void*, size_t, void*) {
    slow_entered = true;
    while (!slow_release) {
        delay_millis(1);
    }
    delay_millis(20);
    slow_returned = true;
}

EventChannel slow_channel = { .name = "test_slow", .max_size = 0, .internal = nullptr };

} // namespace

TEST_CASE("event_unsubscribe from another task waits for the running callback") {
    slow_entered = false;
    slow_release = false;
    slow_returned = false;
    EventSubscription* sub = nullptr;
    REQUIRE_EQ(event_subscribe_callback(&slow_channel, nullptr, slow_callback, nullptr, &sub), ERROR_NONE);

    auto* emitter = thread_alloc_full("event_emitter", 4096, [](void*) -> int32_t {
        return event_emit(&slow_channel, nullptr, nullptr, 0);
    }, nullptr, -1);
    REQUIRE(emitter != nullptr);
    CHECK_EQ(thread_start(emitter), ERROR_NONE);
    while (!slow_entered) {
        delay_millis(1);
    }

    slow_release = true;
    CHECK_EQ(event_unsubscribe(sub), ERROR_NONE);
    CHECK(slow_returned.load());

    CHECK_EQ(thread_join(emitter, 1000, 1), ERROR_NONE);
    thread_free(emitter);
}

TEST_CASE("two subscriptions with the same callback are told apart") {
    static EventChannel channel = { .name = "test_shared", .max_size = sizeof(int), .internal = nullptr };
    Counter first;
    Counter second;
    EventSubscription* first_sub = nullptr;
    EventSubscription* second_sub = nullptr;
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, count_event, &first, &first_sub), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, count_event, &second, &second_sub), ERROR_NONE);

    CHECK_EQ(event_unsubscribe(first_sub), ERROR_NONE);
    const int value = 5;
    CHECK_EQ(event_emit(&channel, nullptr, &value, sizeof(value)), ERROR_NONE);
    CHECK_EQ(first.calls.load(), 0);
    CHECK_EQ(second.calls.load(), 1);
    CHECK_EQ(event_unsubscribe(second_sub), ERROR_NONE);
}

namespace {

struct Many {
    std::atomic<int> calls { 0 };
};

void count_many(const void*, const void*, size_t, void* context) {
    static_cast<Many*>(context)->calls++;
}

} // namespace

TEST_CASE("event_emit calls more callbacks than fit on the stack") {
    static EventChannel channel = { .name = "test_many", .max_size = 0, .internal = nullptr };
    Many many;
    EventSubscription* subs[20] = {};
    for (auto& sub : subs) {
        REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, count_many, &many, &sub), ERROR_NONE);
    }
    CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
    CHECK_EQ(many.calls.load(), 20);
    for (auto* sub : subs) {
        CHECK_EQ(event_unsubscribe(sub), ERROR_NONE);
    }
}

namespace {

struct UnsubscribeOther {
    EventSubscription* other = nullptr;
    int calls = 0;
};

} // namespace

TEST_CASE("an event callback can unsubscribe a later callback of the same event") {
    static EventChannel channel = { .name = "test_unsubscribe_other", .max_size = sizeof(int), .internal = nullptr };
    UnsubscribeOther context;
    Counter later;
    EventSubscription* first = nullptr;
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, [](const void*, const void*, size_t, void* context) {
        auto* unsubscribe = static_cast<UnsubscribeOther*>(context);
        unsubscribe->calls++;
        if (unsubscribe->other != nullptr) {
            CHECK_EQ(event_unsubscribe(unsubscribe->other), ERROR_NONE);
            unsubscribe->other = nullptr;
        }
    }, &context, &first), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, count_event, &later, &context.other), ERROR_NONE);

    CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
    CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
    CHECK_EQ(context.calls, 2);
    CHECK_EQ(later.calls.load(), 0);
    CHECK_EQ(event_unsubscribe(first), ERROR_NONE);
}
