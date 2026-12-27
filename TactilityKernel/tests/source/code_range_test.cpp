// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <tactility/code_range.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/concurrent/timer.h>
#include <tactility/delay.h>
#include <tactility/event.h>

#include <atomic>

namespace {

EventChannel channel = { .name = "code_range_test", .max_size = sizeof(int), .internal = nullptr };

/** A range with only the entry point of the function */
template<typename Function>
CodeRange range_of_function(Function* function) {
    const auto start = reinterpret_cast<uintptr_t>(function);
    return { start, start + 1 };
}

void count_call(void* context) {
    ++*static_cast<std::atomic<int>*>(context);
}

void count_other_call(void* context) {
    // Not the same code as count_call(), so the linker can't merge the two
    *static_cast<std::atomic<int>*>(context) += 2;
}

void count_event(const void*, const void*, size_t, void* context) {
    ++*static_cast<std::atomic<int>*>(context);
}

__attribute__((noinline)) error_t subscribe_queue(TaskEventGroup* group, EventSubscription** out_subscription) {
    const error_t error = event_subscribe_queue(&channel, nullptr, group, 2, out_subscription);
    // Keeps the call above from becoming a tail call, which has another return address
    asm volatile("");
    return error;
}

std::atomic<bool> callback_entered { false };
std::atomic<bool> callback_finished { false };

void slow_event(const void*, const void*, size_t, void*) {
    callback_entered = true;
    delay_millis(50);
    callback_finished = true;
}

void slow_timer(void*) {
    callback_entered = true;
    delay_millis(50);
    callback_finished = true;
}

std::atomic<bool> thread_may_end { false };

int32_t waiting_thread(void*) {
    while (!thread_may_end) {
        delay_millis(1);
    }
    return 7;
}

Mutex thread_mutex {};
std::atomic<bool> thread_mutex_released { false };

/** Holds the mutex nearly all the time */
int32_t locking_thread(void*) {
    while (true) {
        mutex_lock(&thread_mutex);
        delay_ticks(30);
        mutex_unlock(&thread_mutex);
        thread_mutex_released = true;
        delay_ticks(3);
    }
}

int32_t locked_thread(void*) {
    mutex_lock(&thread_mutex);
    while (true) {
        delay_ticks(1);
    }
}

void slow_unsubscribe_event(const void*, const void*, size_t, void* context) {
    callback_entered = true;
    delay_millis(50);
    event_unsubscribe(*static_cast<EventSubscription**>(context));
    callback_finished = true;
}

struct FullQueue {
    Timer* freed_timer = nullptr;
    std::atomic<bool> finished { false };
};

void free_other_timer_with_full_queue(void* context) {
    auto* test = static_cast<FullQueue*>(context);
    while (timer_set_pending_callback(nullptr, [](void*, uint32_t) {}, nullptr, 0, 0) == ERROR_NONE) {
    }
    timer_free(test->freed_timer);
    test->finished = true;
}

void free_own_timer(void* context) {
    auto* timer = static_cast<std::atomic<Timer*>*>(context);
    timer_free(timer->exchange(nullptr));
}

} // namespace

TEST_CASE("code_range_disarm stops the timers of the range only") {
    std::atomic<int> calls { 0 };
    std::atomic<int> other_calls { 0 };
    Timer* timer = timer_alloc(TIMER_TYPE_PERIODIC, 5, count_call, &calls);
    Timer* other = timer_alloc(TIMER_TYPE_PERIODIC, 5, count_other_call, &other_calls);
    REQUIRE_EQ(timer_start(timer), ERROR_NONE);
    REQUIRE_EQ(timer_start(other), ERROR_NONE);
    delay_millis(30);
    CHECK_GT(calls, 0);

    const CodeRange range = range_of_function(count_call);
    CHECK_EQ(code_range_disarm(&range, 1).timers, 1);
    const int calls_before = calls;
    const int other_before = other_calls;
    // Code that is being unloaded can still use its timer
    CHECK_EQ(timer_start(timer), ERROR_NONE);
    delay_millis(30);
    CHECK_EQ(calls, calls_before);
    CHECK_GT(other_calls, other_before);
    timer_free(timer);

    code_range_release(1);
    timer_free(other);
}

TEST_CASE("code_range_release only frees what the owner disarmed") {
    std::atomic<int> calls { 0 };
    Timer* timer = timer_alloc(TIMER_TYPE_PERIODIC, 5, count_call, &calls);
    const CodeRange range = range_of_function(count_call);
    CHECK_EQ(code_range_disarm(&range, 2).timers, 1);
    code_range_release(3);
    CHECK_FALSE(timer_is_running(timer));
    CHECK_EQ(code_range_disarm(&range, 3).timers, 0);
    code_range_release(2);
}

TEST_CASE("timer_free waits for a callback that is running") {
    callback_entered = false;
    callback_finished = false;
    Timer* timer = timer_alloc(TIMER_TYPE_ONCE, 1, slow_timer, nullptr);
    REQUIRE_EQ(timer_start(timer), ERROR_NONE);
    while (!callback_entered) {
        delay_millis(1);
    }
    timer_free(timer);
    CHECK(callback_finished);
}

TEST_CASE("a timer callback can free its own timer") {
    std::atomic<Timer*> timer { nullptr };
    timer = timer_alloc(TIMER_TYPE_PERIODIC, 5, free_own_timer, &timer);
    REQUIRE_EQ(timer_start(timer), ERROR_NONE);
    for (int waited = 0; timer != nullptr && waited < 1000; waited++) {
        delay_millis(1);
    }
    CHECK_EQ(timer.load(), nullptr);
    delay_millis(20);
}

TEST_CASE("code_range_disarm removes callback subscriptions, and waits for a callback that is running") {
    std::atomic<int> calls { 0 };
    EventSubscription* counting = nullptr;
    EventSubscription* slow = nullptr;
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, count_event, &calls, &counting), ERROR_NONE);
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, slow_event, nullptr, &slow), ERROR_NONE);
    callback_entered = false;
    callback_finished = false;
    Thread* emitter = thread_alloc_full("emitter", 8192, [](void*) -> int32_t {
        return static_cast<int32_t>(event_emit(&channel, nullptr, nullptr, 0));
    }, nullptr, -1);
    REQUIRE_EQ(thread_start(emitter), ERROR_NONE);
    while (!callback_entered) {
        delay_millis(1);
    }

    const CodeRange range = range_of_function(slow_event);
    CHECK_EQ(code_range_disarm(&range, 4).subscriptions, 1);
    CHECK(callback_finished);
    callback_finished = false;
    CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
    CHECK_FALSE(callback_finished);
    CHECK_EQ(calls, 2);

    // A destructor that runs while the code is unloaded
    CHECK_EQ(event_unsubscribe(slow), ERROR_NONE);
    code_range_release(4);
    CHECK_EQ(event_unsubscribe(counting), ERROR_NONE);
    CHECK_EQ(thread_join(emitter, pdMS_TO_TICKS(1000), 1), ERROR_NONE);
    thread_free(emitter);
}

TEST_CASE("code_range_disarm removes queue subscriptions by the code that subscribed, without using their event group") {
    TaskEventGroup group {};
    task_event_group_construct(&group);
    EventSubscription* subscription = nullptr;
    EventSubscription* other = nullptr;
    REQUIRE_EQ(event_subscribe_queue(&channel, nullptr, nullptr, 2, &other), ERROR_NONE);
    REQUIRE_EQ(subscribe_queue(&group, &subscription), ERROR_NONE);

    // The call is in the first bytes of the function
    const auto start = reinterpret_cast<uintptr_t>(subscribe_queue);
    const CodeRange range = { start, start + 64 };
    CHECK_EQ(code_range_disarm(&range, 5).subscriptions, 1);
    task_event_group_destruct(&group);

    int value = 1;
    CHECK_EQ(event_emit(&channel, nullptr, &value, sizeof(value)), ERROR_NONE);
    CHECK_EQ(event_poll(subscription, nullptr, &value, sizeof(value), nullptr), ERROR_TIMEOUT);
    CHECK_EQ(event_poll(other, nullptr, &value, sizeof(value), nullptr), ERROR_NONE);
    code_range_release(5);
    CHECK_EQ(event_unsubscribe(other), ERROR_NONE);
}

TEST_CASE("code_range_end_threads lets threads end by themselves") {
    thread_may_end = false;
    Thread* thread = thread_alloc_full("waiting", 4096, waiting_thread, nullptr, -1);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    Timer* timer = timer_alloc(TIMER_TYPE_ONCE, pdMS_TO_TICKS(30), [](void*) { thread_may_end = true; }, nullptr);
    REQUIRE_EQ(timer_start(timer), ERROR_NONE);
    const CodeRange range = range_of_function(waiting_thread);
    CHECK_EQ(code_range_end_threads(&range, 2000), 0);
    CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(1000), 1), ERROR_NONE);
    CHECK_EQ(thread_get_return_code(thread), 7);
    thread_free(thread);
    timer_free(timer);
}

TEST_CASE("code_range_end_threads deletes threads that don't end") {
    thread_may_end = false;
    Thread* thread = thread_alloc_full("waiting", 4096, waiting_thread, nullptr, -1);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    const CodeRange range = range_of_function(waiting_thread);
    CHECK_EQ(code_range_end_threads(&range, 20), 1);
    CHECK_EQ(thread_get_state(thread), THREAD_STATE_STOPPED);
    CHECK_EQ(thread_join(thread, 1, 1), ERROR_NONE);
    thread_free(thread);
}

TEST_CASE("code_range_end_threads deletes a thread when it doesn't hold a mutex") {
    mutex_construct(&thread_mutex);
    Thread* thread = thread_alloc_full("locking", 4096, locking_thread, nullptr, -1);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    thread_mutex_released = false;
    while (!thread_mutex_released) {
        delay_ticks(1);
    }
    const CodeRange range = range_of_function(locking_thread);
    CHECK_EQ(code_range_end_threads(&range, 15), 1);
    REQUIRE(mutex_try_lock(&thread_mutex, 100));
    mutex_unlock(&thread_mutex);
    mutex_destruct(&thread_mutex);
    thread_free(thread);
}

TEST_CASE("code_range_end_threads deletes a thread that never releases its mutex") {
    mutex_construct(&thread_mutex);
    Thread* thread = thread_alloc_full("locked", 4096, locked_thread, nullptr, -1);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    const CodeRange range = range_of_function(locked_thread);
    CHECK_EQ(code_range_end_threads(&range, 20), 1);
    CHECK_EQ(thread_get_state(thread), THREAD_STATE_STOPPED);
    // The mutex isn't destructed, as FreeRTOS refers to it from the deleted task
    thread_free(thread);
}

TEST_CASE("a callback can end its subscription while code_range_disarm waits for it") {
    EventSubscription* subscription = nullptr;
    REQUIRE_EQ(event_subscribe_callback(&channel, nullptr, slow_unsubscribe_event, &subscription, &subscription), ERROR_NONE);
    callback_entered = false;
    callback_finished = false;
    Thread* emitter = thread_alloc_full("emitter", 8192, [](void*) -> int32_t {
        return static_cast<int32_t>(event_emit(&channel, nullptr, nullptr, 0));
    }, nullptr, -1);
    REQUIRE_EQ(thread_start(emitter), ERROR_NONE);
    while (!callback_entered) {
        delay_millis(1);
    }
    const CodeRange range = range_of_function(slow_unsubscribe_event);
    CHECK_EQ(code_range_disarm(&range, 6).subscriptions, 1);
    CHECK(callback_finished);
    CHECK_EQ(thread_join(emitter, pdMS_TO_TICKS(1000), 1), ERROR_NONE);
    thread_free(emitter);
    code_range_release(6);
}

TEST_CASE("a timer callback can free another timer while the queue of the timer task is full") {
    std::atomic<int> calls { 0 };
    FullQueue test;
    test.freed_timer = timer_alloc(TIMER_TYPE_PERIODIC, 5, count_call, &calls);
    REQUIRE_EQ(timer_start(test.freed_timer), ERROR_NONE);
    Timer* timer = timer_alloc(TIMER_TYPE_ONCE, 1, free_other_timer_with_full_queue, &test);
    REQUIRE_EQ(timer_start(timer), ERROR_NONE);
    for (int waited = 0; !test.finished && waited < 2000; waited++) {
        delay_millis(1);
    }
    REQUIRE(test.finished);
    const int calls_before = calls;
    // Allocating a timer deletes it
    timer_free(timer_alloc(TIMER_TYPE_ONCE, 1, count_call, &calls));
    delay_millis(30);
    CHECK_EQ(calls, calls_before);
    timer_free(timer);
}

TEST_CASE("event_subscription_detach_group makes a subscription stop using its event group") {
    EventSubscription* subscription = nullptr;
    {
        TaskEventGroup group {};
        task_event_group_construct(&group);
        REQUIRE_EQ(event_subscribe_queue(&channel, nullptr, &group, 1, &subscription), ERROR_NONE);
        event_subscription_detach_group(subscription);
        CHECK_EQ(event_emit(&channel, nullptr, nullptr, 0), ERROR_NONE);
        CHECK_EQ(task_event_group_wait_any(&group, nullptr, 0), ERROR_TIMEOUT);
        task_event_group_destruct(&group);
    }
    int value = 0;
    CHECK_EQ(event_poll(subscription, nullptr, &value, sizeof(value), nullptr), ERROR_NONE);
    CHECK_EQ(event_unsubscribe(subscription), ERROR_NONE);
}
