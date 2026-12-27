#include "doctest.h"

#include <app/event.h>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/time.h>

// app_event_emit() is declared in app-module's private app/private/event.h (PRIV_INCLUDE_DIRS,
// not exposed to this test target) - declared directly here, same as app_manager_test.cpp does
// for app_internal_loader_service_manifest.
extern "C" error_t app_event_emit(AppInstanceId app_instance_id, const struct AppEvent* event);

TEST_CASE("app_event_subscribe/_poll deliver events in FIFO order") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    CHECK_EQ(app_event_subscribe_with_app_id(&sub, &event_group, 1), ERROR_NONE);

    for (uint32_t i = 0; i < 3; i++) {
        AppEvent event { .type = APP_EVENT_RESULT, .timestamp = 0, .result = { .launch_id = i, .result = 0 } };
        CHECK_EQ(app_event_emit(1, &event), ERROR_NONE);
    }

    for (uint32_t i = 0; i < 3; i++) {
        AppEvent out {};
        CHECK_EQ(app_event_poll(&sub, &out), ERROR_NONE);
        CHECK_EQ(out.type, APP_EVENT_RESULT);
        CHECK_EQ(out.result.launch_id, i);
    }

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}

TEST_CASE("app_event_emit only delivers to subscriptions for that app_instance_id") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    app_event_subscribe_with_app_id(&sub, &event_group, 10);

    AppEvent event { .type = APP_EVENT_CLOSE, .timestamp = 0, .result = {} };
    CHECK_EQ(app_event_emit(11, &event), ERROR_NOT_FOUND);

    AppEvent out {};
    CHECK_EQ(app_event_poll(&sub, &out), ERROR_TIMEOUT);

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}

TEST_CASE("app_event_emit returns ERROR_RESOURCE and drops a signal once a subscription's queue is full") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    app_event_subscribe_with_app_id(&sub, &event_group, 20);

    for (uint32_t i = 0; i < APP_EVENT_QUEUE_CAPACITY; i++) {
        AppEvent event { .type = APP_EVENT_SIGNAL, .timestamp = 0, .signal = { .sig = static_cast<int>(i) } };
        CHECK_EQ(app_event_emit(20, &event), ERROR_NONE);
    }

    // Queue is now full; this one should be dropped.
    AppEvent overflow_event { .type = APP_EVENT_SIGNAL, .timestamp = 0, .signal = { .sig = 999 } };
    CHECK_EQ(app_event_emit(20, &overflow_event), ERROR_RESOURCE);

    // The already-queued events survive, in order, and the dropped one never arrives.
    for (uint32_t i = 0; i < APP_EVENT_QUEUE_CAPACITY; i++) {
        AppEvent out {};
        CHECK_EQ(app_event_poll(&sub, &out), ERROR_NONE);
        CHECK_EQ(out.signal.sig, static_cast<int>(i));
    }
    AppEvent out {};
    CHECK_EQ(app_event_poll(&sub, &out), ERROR_TIMEOUT);

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}

TEST_CASE("app_event_emit keeps results and a close request when a subscription's queue is full") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    AppEventSubscription sub {};
    app_event_subscribe_with_app_id(&sub, &event_group, 21);

    constexpr uint32_t RESULT_COUNT = APP_EVENT_QUEUE_CAPACITY * 3;
    for (uint32_t i = 0; i < RESULT_COUNT; i++) {
        AppEvent event { .type = APP_EVENT_RESULT, .timestamp = 0, .result = { .launch_id = i, .result = 0 } };
        CHECK_EQ(app_event_emit(21, &event), ERROR_NONE);
    }
    CHECK_EQ(app_event_emit_close(21), ERROR_NONE);
    // The app closes once
    CHECK_EQ(app_event_emit_close(21), ERROR_NONE);

    AppEvent out {};
    for (uint32_t i = 0; i < RESULT_COUNT; i++) {
        REQUIRE_EQ(app_event_poll(&sub, &out), ERROR_NONE);
        CHECK_EQ(out.type, APP_EVENT_RESULT);
        CHECK_EQ(out.result.launch_id, i);
    }
    REQUIRE_EQ(app_event_poll(&sub, &out), ERROR_NONE);
    CHECK_EQ(out.type, APP_EVENT_CLOSE);
    CHECK_EQ(app_event_poll(&sub, &out), ERROR_TIMEOUT);

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}

TEST_CASE("app_event_unsubscribe stops further delivery") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    app_event_subscribe_with_app_id(&sub, &event_group, 30);

    CHECK_EQ(app_event_unsubscribe(&sub), ERROR_NONE);
    CHECK_EQ(app_event_unsubscribe(&sub), ERROR_NOT_FOUND);

    AppEvent event { .type = APP_EVENT_CLOSE, .timestamp = 0, .result = {} };
    CHECK_EQ(app_event_emit(30, &event), ERROR_NOT_FOUND);

    task_event_group_destruct(&event_group);
}

TEST_CASE("app_event_poll times out when no event has arrived") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    app_event_subscribe_with_app_id(&sub, &event_group, 40);

    AppEvent out {};
    CHECK_EQ(app_event_poll(&sub, &out), ERROR_TIMEOUT);

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}

TEST_CASE("app_event_emit stamps the event with the current boot-relative time") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    app_event_subscribe_with_app_id(&sub, &event_group, 50);

    auto before = static_cast<uint64_t>(get_micros_since_boot());
    AppEvent event { .type = APP_EVENT_CLOSE, .timestamp = 0, .result = {} };
    app_event_emit(50, &event);
    auto after = static_cast<uint64_t>(get_micros_since_boot());

    AppEvent out {};
    REQUIRE_EQ(app_event_poll(&sub, &out), ERROR_NONE);
    CHECK_GE(out.timestamp, before);
    CHECK_LE(out.timestamp, after);

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}

TEST_CASE("task_event_group_wait wakes when the event is emitted from another task") {
    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    CHECK_EQ(app_event_subscribe_with_app_id(&sub, &event_group, 60), ERROR_NONE);

    auto* thread = thread_alloc_full(
        "app-event-emitter",
        4096,
        [](void*) -> int32_t {
            delay_millis(20);
            AppEvent event { .type = APP_EVENT_CLOSE, .timestamp = 0, .result = {} };
            app_event_emit(60, &event);
            return 0;
        },
        nullptr,
        -1
    );
    CHECK_EQ(thread_start(thread), ERROR_NONE);

    CHECK_EQ(task_event_group_wait(&event_group, sub.bit, false, nullptr, pdMS_TO_TICKS(2000)), ERROR_NONE);
    AppEvent out {};
    CHECK_EQ(app_event_poll(&sub, &out), ERROR_NONE);
    CHECK_EQ(out.type, APP_EVENT_CLOSE);

    CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
    thread_free(thread);

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
}
