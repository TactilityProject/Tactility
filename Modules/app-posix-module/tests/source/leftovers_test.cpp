// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/event.h>
#include <app/loader.h>
#include <app/manager.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <service/manager.h>

#include <tactility/delay.h>
#include <tactility/event.h>
#include <tactility/system_event.h>

#include <atomic>
#include <dlfcn.h>
#include <string>
#include <vector>

extern ServiceManifest loader_service_manifest;

extern "C" {
std::atomic<int> leftovers_calls { 0 };
std::atomic<bool> leftovers_ready { false };
}

namespace {

std::vector<AppInstancePhase> phases;
std::atomic<AppInstanceId> observed_id { 0 };
bool code_was_loaded_when_ended = false;

/** Lets two instances end at the same time, in a fixed order */
struct SharedEnd {
    std::atomic<bool> active { false };
    std::atomic<AppInstanceId> first { 0 };
    std::atomic<bool> both_loaded { false };
    std::atomic<bool> first_ending { false };
    std::atomic<bool> last_ended { false };
    std::atomic<int> timeouts { 0 };

    void wait(const std::atomic<bool>& flag) {
        for (int waited = 0; !flag; waited++) {
            if (waited == 3000) {
                timeouts++;
                return;
            }
            delay_millis(1);
        }
    }

    void on_phase(AppInstanceId id, AppInstancePhase phase) {
        AppInstanceId none = 0;
        first.compare_exchange_strong(none, id);
        const bool is_first = first == id;
        if (phase == APP_INSTANCE_PHASE_STARTING) {
            wait(is_first ? both_loaded : first_ending);
        } else if (phase == APP_INSTANCE_PHASE_ENDING && is_first) {
            first_ending = true;
        } else if (phase == APP_INSTANCE_PHASE_ENDED && is_first) {
            wait(last_ended);
            // The last instance would be finished by then if it didn't wait
            delay_millis(100);
        } else if (phase == APP_INSTANCE_PHASE_ENDED) {
            last_ended = true;
        }
    }
} shared_end;

void on_app_instance(const AppInstanceInfo* info, AppInstancePhase phase) {
    if (std::string(info->app_id) != "test.posix.leftovers") {
        return;
    }
    if (shared_end.active) {
        shared_end.on_phase(info->id, phase);
        return;
    }
    phases.push_back(phase);
    if (phase == APP_INSTANCE_PHASE_ENDED) {
        void* handle = dlopen(LEFTOVERS_FIXTURE_APP_PATH, RTLD_NOW | RTLD_NOLOAD);
        code_was_loaded_when_ended = handle != nullptr && info->code.end > info->code.start;
        if (handle != nullptr) {
            dlclose(handle);
        }
    }
}

bool is_loaded() {
    void* handle = dlopen(LEFTOVERS_FIXTURE_APP_PATH, RTLD_NOW | RTLD_NOLOAD);
    if (handle != nullptr) {
        dlclose(handle);
    }
    return handle != nullptr;
}

/** @return the id of the instance, which has ended */
AppInstanceId run_fixture(const char* end, const char* tasks) {
    if (service_manager_find_instance(APP_LOADER_PATH_SERVICE_ID) == nullptr) {
        service_manager_add(&loader_service_manifest, /*auto_start=*/true);
    }
    REQUIRE_EQ(app_scheduler_add_listener(on_app_instance), ERROR_NONE);
    AppManifest manifest { "test.posix.leftovers", "Leftovers", APP_CATEGORY_USER, { APP_LOCATION_PATH, const_cast<char*>(LEFTOVERS_FIXTURE_APP_PATH) } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);
    phases.clear();
    code_was_loaded_when_ended = false;
    leftovers_ready = false;
    leftovers_calls = 0;

    const char* argv[] = { LEFTOVERS_FIXTURE_APP_PATH, end, tasks };
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.posix.leftovers", &context), ERROR_NONE);
    app_start_context_set_arguments_ext(&context, 3, argv);
    AppInstanceId id = 0;
    REQUIRE_EQ(app_start_with_context(&context, &id), ERROR_NONE);
    // Events arrive all the time, also while the app ends
    for (int waited = 0; waited < 5000 && app_manager_get_state(id) != APP_INSTANCE_STATE_STOPPED; waited++) {
        system_event_emit(KERNEL_EVENT_TIME_CHANGED, nullptr, 0);
        app_event_emit_close(leftovers_ready ? id : 0);
        delay_millis(1);
    }
    CHECK_EQ(app_manager_get_state(id), APP_INSTANCE_STATE_STOPPED);
    CHECK(leftovers_ready);
    CHECK_GT(leftovers_calls, 0);
    app_manager_remove("test.posix.leftovers");
    return id;
}

void check_nothing_left(AppInstanceId id) {
    CHECK(code_was_loaded_when_ended);
    CHECK_FALSE(is_loaded());
    CHECK_EQ(app_event_emit_close(id), ERROR_NOT_FOUND);
    CHECK_EQ(service_manager_find_manifest("leftover"), nullptr);
    CHECK_EQ(service_manager_get_state("leftover"), SERVICE_STATE_STOPPED);
    // Would run unloaded code
    const int calls = leftovers_calls;
    for (int i = 0; i < 30; i++) {
        CHECK_EQ(system_event_emit(KERNEL_EVENT_TIME_CHANGED, nullptr, 0), ERROR_NONE);
        delay_millis(1);
    }
    CHECK_EQ(leftovers_calls, calls);
}

} // namespace

TEST_CASE("an app that returns with timers and subscriptions has them removed before it's unloaded") {
    check_nothing_left(run_fixture("return", ""));
    CHECK_EQ(phases, std::vector { APP_INSTANCE_PHASE_STARTING, APP_INSTANCE_PHASE_ENDING, APP_INSTANCE_PHASE_ENDED, APP_INSTANCE_PHASE_UNLOADED });
}

TEST_CASE("an app that returns with running tasks has them ended before it's unloaded") {
    check_nothing_left(run_fixture("return", "tasks"));
}

TEST_CASE("an app that calls exit() has what it left behind removed before it's unloaded") {
    const AppInstanceId id = run_fixture("exit", "tasks");
    // The binary is unloaded once the task has unwound its stack
    for (int waited = 0; waited < 2000 && is_loaded(); waited++) {
        delay_millis(1);
    }
    check_nothing_left(id);
    // The next start finishes it
    check_nothing_left(run_fixture("return", ""));
}

TEST_CASE("the last instance of a binary releases what its static destructors use after the other ones unloaded it") {
    // Also adds the listener and the loader
    run_fixture("return", "");
    AppManifest manifest { "test.posix.leftovers", "Leftovers", APP_CATEGORY_USER, { APP_LOCATION_PATH, const_cast<char*>(LEFTOVERS_FIXTURE_APP_PATH) } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);
    const char* argv[] = { LEFTOVERS_FIXTURE_APP_PATH, "return", "" };
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.posix.leftovers", &context), ERROR_NONE);
    app_start_context_set_arguments_ext(&context, 3, argv);

    AppInstanceId first = 0;
    AppInstanceId last = 0;
    shared_end.active = true;
    REQUIRE_EQ(app_start_with_context(&context, &first), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context, &last), ERROR_NONE);
    shared_end.both_loaded = true;
    for (const AppInstanceId id : { first, last }) {
        for (int waited = 0; waited < 5000 && app_manager_get_state(id) != APP_INSTANCE_STATE_STOPPED; waited++) {
            delay_millis(1);
        }
        CHECK_EQ(app_manager_get_state(id), APP_INSTANCE_STATE_STOPPED);
    }
    shared_end.active = false;
    CHECK_EQ(shared_end.timeouts, 0);
    CHECK_FALSE(is_loaded());
    app_manager_remove("test.posix.leftovers");
}
