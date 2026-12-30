// SPDX-License-Identifier: Apache-2.0
#include <app/event.h>

#include <service/manager.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/concurrent/timer.h>
#include <tactility/delay.h>
#include <tactility/event.h>
#include <tactility/system_event.h>

#include "FreeRTOS.h"
#include "task.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

// Provided by the test binary
extern "C" std::atomic<int> leftovers_calls;
extern "C" std::atomic<bool> leftovers_ready;

namespace {

void on_timer(void*) {
    leftovers_calls++;
}

void on_event(const void*, const void*, size_t, void*) {
    leftovers_calls++;
}

int32_t thread_main(void*) {
    while (true) {
        leftovers_calls++;
        delay_millis(5);
    }
}

void task_main(void*) {
    while (true) {
        leftovers_calls++;
        delay_millis(5);
    }
}

const ServiceManifest service_manifest = {
    .id = "leftover",
    .create_service = [](const ServiceManifest*) -> void* { return nullptr; },
    .destroy_service = [](const ServiceManifest*, void*) {},
    .on_start = nullptr,
    .on_stop = nullptr,
};

/** Frees while the binary is unloaded, after the system stopped what it frees */
struct StaticOwner {
    Timer* timer = nullptr;
    EventSubscription* subscription = nullptr;

    ~StaticOwner() {
        // Only works on a task
        delay_millis(5);
        if (timer != nullptr) {
            timer_free(timer);
        }
        if (subscription != nullptr) {
            event_unsubscribe(subscription);
        }
    }
};

StaticOwner static_owner;

/** Keeps pointers to its own frame registered after it returned */
__attribute__((noinline)) bool leave_behind(bool with_tasks) {
    TaskEventGroup group {};
    task_event_group_construct(&group);
    AppEventSubscription app_events {};
    EventSubscription* subscription = nullptr;
    EventChannel* channel = system_event_channel(KERNEL_EVENT_TIME_CHANGED);

    Timer* timer = timer_alloc(TIMER_TYPE_PERIODIC, 2, on_timer, nullptr);
    static_owner.timer = timer_alloc(TIMER_TYPE_PERIODIC, 2, on_timer, nullptr);
    bool success = timer != nullptr && static_owner.timer != nullptr
        && timer_start(timer) == ERROR_NONE && timer_start(static_owner.timer) == ERROR_NONE
        && app_event_subscribe(&app_events, &group) == ERROR_NONE
        && event_subscribe_queue(channel, nullptr, &group, 4, &subscription) == ERROR_NONE
        && event_subscribe_callback(channel, nullptr, on_event, nullptr, &subscription) == ERROR_NONE
        && event_subscribe_callback(channel, nullptr, on_event, nullptr, &static_owner.subscription) == ERROR_NONE;
    if (success && with_tasks) {
        Thread* thread = thread_alloc_full("leftover", 8192, thread_main, nullptr, -1);
        success = thread != nullptr && thread_start(thread) == ERROR_NONE
            && xTaskCreate(task_main, "leftover", 8192 / sizeof(StackType_t), nullptr, 1, nullptr) == pdPASS;
    }
    // Another instance of this app can have registered it already
    success = success && (service_manager_find_manifest(service_manifest.id) != nullptr || service_manager_add(&service_manifest, true) == ERROR_NONE);
    // Long enough for every callback to have run
    delay_millis(20);
    return success;
}

} // namespace

extern "C" int32_t main(int argc, char* argv[]) {
    const bool success = leave_behind(argc > 2 && strcmp(argv[2], "tasks") == 0);
    leftovers_ready = success;
    if (argc > 1 && strcmp(argv[1], "exit") == 0) {
        exit(success ? 0 : 1);
    }
    return success ? 0 : 1;
}
