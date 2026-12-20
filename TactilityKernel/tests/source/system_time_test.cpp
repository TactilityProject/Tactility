#include "doctest.h"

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

static void count_time_changed(SystemEvent* /*event*/, void* /*context*/) {
    time_changed_count++;
}

TEST_CASE("system_time_set is not supported without a function") {
    system_time_set_function(nullptr);
    CHECK(system_time_is_synced());
    CHECK_EQ(system_time_set(1000), ERROR_NOT_SUPPORTED);
}

TEST_CASE("system_time_set calls the function and emits the time changed event") {
    CHECK_EQ(system_event_callback_add(KERNEL_EVENT_TIME_CHANGED, count_time_changed, nullptr), ERROR_NONE);
    time_changed_count = 0;

    system_time_set_function(fail_set_time);
    CHECK_EQ(system_time_set(1000), ERROR_RESOURCE);
    CHECK_EQ(time_changed_count, 0);

    system_time_set_function(record_set_time);
    CHECK_EQ(system_time_set(1735689600123), ERROR_NONE);
    CHECK_EQ(last_set_time_ms, 1735689600123);
    CHECK_EQ(time_changed_count, 1);
    CHECK(system_time_is_synced());

    system_event_callback_remove(KERNEL_EVENT_TIME_CHANGED, count_time_changed);
    system_time_set_function(nullptr);
}
