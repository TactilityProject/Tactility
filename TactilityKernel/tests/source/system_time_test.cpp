#include "doctest.h"

#include <tactility/event.h>
#include <tactility/system_event.h>
#include <tactility/system_time.h>

static int64_t last_set_time_ms = 0;
static int time_changed_count = 0;

static error_t record_set_time(int64_t unix_time_ms) {
    last_set_time_ms = unix_time_ms;
    return ERROR_NONE;
}

static error_t fail_set_time(int64_t /*unix_time_ms*/) {
    return ERROR_RESOURCE;
}

static void count_time_changed(const void*, const void*, size_t, void*) {
    time_changed_count++;
}

TEST_CASE("system_time_set is not supported without a function") {
    system_time_set_function(nullptr);
    CHECK(system_time_is_synced());
    CHECK_EQ(system_time_set(1000), ERROR_NOT_SUPPORTED);
}

TEST_CASE("system_time_set calls the function and emits the time changed event") {
    EventSubscription* subscription = nullptr;
    CHECK_EQ(event_subscribe_callback(system_event_channel(KERNEL_EVENT_TIME_CHANGED), nullptr, count_time_changed, nullptr, &subscription), ERROR_NONE);
    time_changed_count = 0;

    system_time_set_function(fail_set_time);
    CHECK_EQ(system_time_set(1000), ERROR_RESOURCE);
    CHECK_EQ(time_changed_count, 0);

    system_time_set_function(record_set_time);
    CHECK_EQ(system_time_set(1735689600123), ERROR_NONE);
    CHECK_EQ(last_set_time_ms, 1735689600123);
    CHECK_EQ(time_changed_count, 1);
    CHECK(system_time_is_synced());

    event_unsubscribe(subscription);
    system_time_set_function(nullptr);
}
