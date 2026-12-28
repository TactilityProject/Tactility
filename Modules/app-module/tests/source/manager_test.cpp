#include "doctest.h"

#include <app/event.h>
#include <app/loader.h>
#include <app/paths.h>
#include <app/manager.h>
#include <app/private/manager_internal.h>
#include <app/start.h>
#include <app/scheduler.h>

#include <service/manager.h>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern ServiceManifest app_internal_loader_service_manifest;

namespace {

// While set, fake_load() waits, like a loader that reads a large binary from a slow SD card
std::atomic<bool> load_blocked { false };
std::atomic<bool> load_entered { false };
std::atomic<int> run_count { 0 };
std::atomic<int> unload_count { 0 };

error_t fake_load(AppLocation, void** out_runtime) {
    load_entered = true;
    while (load_blocked) {
        delay_millis(1);
    }
    *out_runtime = nullptr;
    return ERROR_NONE;
}

// Stashed by fake_run() on every call, for tests that need to verify exactly what argc/argv it
// received (e.g. that app-module deep-copied the caller's argv) without a getter to query it
// through.
int last_received_argc = -1;
std::vector<std::string> last_received_argv;

// fake_run() runs on the app's own task; stash_received_arguments() writes
// last_received_argc/last_received_argv there while a test thread reads them - wait_for_state()
// only establishes that the instance reached APP_INSTANCE_STATE_ACTIVE (set before
// AppLoaderApi::run() is even called, i.e. before fake_run() runs at all), not that
// stash_received_arguments() has finished writing. This flag is the actual ordering: reset
// before starting the app, set (release) as the last step of stash_received_arguments(), waited
// on (acquire) before a test reads the stashed values.
std::atomic<bool> arguments_stashed { false };

void stash_received_arguments(int argc, char* argv[]) {
    last_received_argc = argc;
    last_received_argv.clear();
    for (int i = 0; i < argc; i++) {
        last_received_argv.emplace_back(argv[i]);
    }
    arguments_stashed.store(true, std::memory_order_release);
}

// A minimal stand-in for a real app's main(): subscribes to its own app_event stream and exits
// as soon as it's asked to close - exactly the contract every app instance (with its own
// dedicated task for its whole lifetime) is expected to follow. If launched with a single
// parameter (app_start_for_result()), acts as a modal dialog instead: returns the
// requested result (argv[0], parsed as an int) immediately (the app's own return value IS the
// delivered APP_EVENT_RESULT.result - see app_scheduler.cpp's thread_main()).
int32_t fake_run(void*, uint32_t /*app_instance_id*/, int argc, char* argv[]) {
    run_count++;
    stash_received_arguments(argc, argv);

    if (argc == 1) {
        // Single-arg shortcut used by the start_for_result() result-delivery tests: returns
        // immediately with argv[0] parsed as the result code, instead of running the normal
        // event loop below. Tests that pass other argc (0, or >1 to check deep-copy) fall
        // through and run the loop as usual.
        return static_cast<int32_t>(strtol(argv[0], nullptr, 10));
    }

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    app_event_subscribe(&sub, &event_group);

    while (true) {
        if (task_event_group_wait_any(&event_group, nullptr, pdMS_TO_TICKS(5000)) != ERROR_NONE) {
            break; // safety net so a bug here can't hang the test suite
        }

        bool done = false;
        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                done = true;
                break;
            }
        }
        if (done) break;
    }

    app_event_unsubscribe(&sub);
    task_event_group_destruct(&event_group);
    return 0;
}

void fake_unload(void*) {
    unload_count++;
}

AppLoaderApi fake_loader_api = {
    .load = fake_load,
    .run = fake_run,
    .unload = fake_unload,
};

void* create_loader_service(const ServiceManifest*) {
    return &fake_loader_api;
}

void destroy_loader_service(const ServiceManifest*, void*) {
}

ServiceManifest fake_loader_manifest = {
    .id = APP_LOADER_PATH_SERVICE_ID,
    .create_service = create_loader_service,
    .destroy_service = destroy_loader_service,
    .on_start = nullptr,
    .on_stop = nullptr,
};

// Checks the registry directly rather than a per-translation-unit static bool, matching
// ensure_memory_loader_registered() below - this is the only file that registers a fake path
// loader, but a second one would silently win the race otherwise (see execute_test.cpp, which
// deliberately avoids needing one at all for exactly this reason).
void ensure_fake_loader_registered() {
    if (service_manager_find_instance(APP_LOADER_PATH_SERVICE_ID) == nullptr) {
        service_manager_add(&fake_loader_manifest, /*auto_start=*/true);
    }
}

// app-module's real APP_LOCATION_MEMORY loader (source/app_internal_loader.cpp) - not a fake,
// since it has no platform dependency and is exactly what a statically-linked app would go
// through. Checks the registry directly rather than a per-translation-unit static bool: other
// test files (stream_test.cpp, io_test.cpp) register the same manifest the same way, and
// doctest doesn't guarantee which file's tests run first.
void ensure_memory_loader_registered() {
    if (service_manager_find_instance(APP_LOADER_MEMORY_SERVICE_ID) == nullptr) {
        service_manager_add(&app_internal_loader_service_manifest, /*auto_start=*/true);
    }
}

// Same subscribe-until-close contract as fake_run() above, but called directly as an AppMainFn -
// this is what a real internal app's entry point looks like.
int32_t fake_app_main(int argc, char* argv[]) {
    return fake_run(nullptr, app_scheduler_current_app_id(), argc, argv);
}

bool wait_for_state(uint32_t instance_id, AppInstanceState target, uint32_t timeout_ms) {
    uint32_t waited = 0;
    while (waited < timeout_ms) {
        if (app_manager_get_state(instance_id) == target) {
            return true;
        }
        delay_millis(10);
        waited += 10;
    }
    return app_manager_get_state(instance_id) == target;
}

bool wait_for_arguments_stashed(uint32_t timeout_ms) {
    uint32_t waited = 0;
    while (waited < timeout_ms) {
        if (arguments_stashed.load(std::memory_order_acquire)) {
            return true;
        }
        delay_millis(10);
        waited += 10;
    }
    return arguments_stashed.load(std::memory_order_acquire);
}

} // namespace

TEST_CASE("app_start activates an app instance, app_manager_stop terminates it") {
    ensure_fake_loader_registered();

    AppManifest manifest { "test.app.a", "Test App A", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    uint32_t instance_id = 0;
    AppStartContext context_a;
    REQUIRE_EQ(app_start_context_from_id("test.app.a", &context_a), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context_a, &instance_id), ERROR_NONE);
    CHECK(wait_for_state(instance_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    CHECK_EQ(app_manager_stop(instance_id), ERROR_NONE);
    CHECK_EQ(app_manager_get_state(instance_id), APP_INSTANCE_STATE_STOPPED);

    app_manager_remove("test.app.a");
}

TEST_CASE("stopping an app that is still loading cancels its start") {
    ensure_fake_loader_registered();
    AppManifest manifest { "test.app.loading", "Loading", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    // The start only returns the id once the app is loaded, so take the next one from an app that started before
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.loading", &context), ERROR_NONE);
    AppInstanceId previous_id = 0;
    REQUIRE_EQ(app_start_with_context(&context, &previous_id), ERROR_NONE);
    REQUIRE_EQ(app_manager_stop(previous_id), ERROR_NONE);
    const AppInstanceId loading_id = previous_id + 1;
    const int runs = run_count;
    const int unloads = unload_count;

    load_entered = false;
    load_blocked = true;
    static std::atomic<error_t> start_result;
    start_result = ERROR_UNDEFINED;
    Thread* starter = thread_alloc_full("starter", 8192, [](void* start_context) -> int32_t {
        AppInstanceId id = 0;
        start_result = app_start_with_context(static_cast<AppStartContext*>(start_context), &id);
        return 0;
    }, &context, -1);
    REQUIRE_EQ(thread_start(starter), ERROR_NONE);
    while (!load_entered) {
        delay_millis(1);
    }

    static std::atomic<error_t> stop_result;
    stop_result = ERROR_UNDEFINED;
    Thread* stopper = thread_alloc_full("stopper", 8192, [](void* id) -> int32_t {
        stop_result = app_manager_stop(static_cast<AppInstanceId>(reinterpret_cast<uintptr_t>(id)));
        return 0;
    }, reinterpret_cast<void*>(static_cast<uintptr_t>(loading_id)), -1);
    REQUIRE_EQ(thread_start(stopper), ERROR_NONE);
    delay_millis(50);
    // The stop waits for the start to give up
    CHECK_EQ(stop_result.load(), ERROR_UNDEFINED);
    CHECK_EQ(app_manager_get_state(loading_id), APP_INSTANCE_STATE_STOPPING);
    load_blocked = false;

    CHECK_EQ(thread_join(starter, pdMS_TO_TICKS(5000), 1), ERROR_NONE);
    CHECK_EQ(thread_join(stopper, pdMS_TO_TICKS(5000), 1), ERROR_NONE);
    thread_free(starter);
    thread_free(stopper);
    CHECK_EQ(start_result.load(), ERROR_CANCELLED);
    CHECK_EQ(stop_result.load(), ERROR_NONE);
    CHECK_EQ(app_manager_get_state(loading_id), APP_INSTANCE_STATE_STOPPED);
    CHECK_EQ(run_count, runs);
    CHECK_EQ(unload_count, unloads + 1);
    app_manager_remove("test.app.loading");
}

TEST_CASE("an app that is stopped before it subscribes to its events still receives the close event") {
    ensure_memory_loader_registered();
    static std::atomic<bool> may_subscribe;
    may_subscribe = false;
    AppMainFn main = [](int argc, char* argv[]) -> int32_t {
        while (!may_subscribe) {
            delay_millis(1);
        }
        return fake_app_main(argc, argv);
    };
    AppManifest manifest { "test.app.late", "Late", APP_CATEGORY_USER, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(main) } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.late", &context), ERROR_NONE);
    AppInstanceId id = 0;
    REQUIRE_EQ(app_start_with_context(&context, &id), ERROR_NONE);

    Thread* stopper = thread_alloc_full("stopper", 8192, [](void* id) -> int32_t {
        return static_cast<int32_t>(app_manager_stop(static_cast<AppInstanceId>(reinterpret_cast<uintptr_t>(id))));
    }, reinterpret_cast<void*>(static_cast<uintptr_t>(id)), -1);
    REQUIRE_EQ(thread_start(stopper), ERROR_NONE);
    delay_millis(50);
    may_subscribe = true;
    CHECK_EQ(thread_join(stopper, pdMS_TO_TICKS(5000), 1), ERROR_NONE);
    CHECK_EQ(thread_get_return_code(stopper), ERROR_NONE);
    thread_free(stopper);
    CHECK_EQ(app_manager_get_state(id), APP_INSTANCE_STATE_STOPPED);
    app_manager_remove("test.app.late");
}

TEST_CASE("app_start never touches another already-running app - every instance gets its own task") {
    ensure_fake_loader_registered();

    AppManifest manifest_b { "test.app.b", "Test App B", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    AppManifest manifest_c { "test.app.c", "Test App C", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest_b), ERROR_NONE);
    REQUIRE_EQ(app_manager_add(&manifest_c), ERROR_NONE);

    uint32_t id_b = 0;
    AppStartContext context_b;
    REQUIRE_EQ(app_start_context_from_id("test.app.b", &context_b), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context_b, &id_b), ERROR_NONE);
    CHECK(wait_for_state(id_b, APP_INSTANCE_STATE_ACTIVE, 1000));

    uint32_t id_c = 0;
    AppStartContext context_c;
    REQUIRE_EQ(app_start_context_from_id("test.app.c", &context_c), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context_c, &id_c), ERROR_NONE);
    CHECK(wait_for_state(id_c, APP_INSTANCE_STATE_ACTIVE, 1000));

    // b is untouched by c starting - both stay Active at once, each with its own task.
    CHECK_EQ(app_manager_get_state(id_b), APP_INSTANCE_STATE_ACTIVE);

    app_manager_stop(id_b);
    app_manager_stop(id_c);
    app_manager_remove("test.app.b");
    app_manager_remove("test.app.c");
}

TEST_CASE("app_start always creates a fresh instance, even for the same manifest id twice") {
    ensure_fake_loader_registered();

    AppManifest manifest { "test.app.twice", "Test App Twice", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    uint32_t id_first = 0;
    AppStartContext context_first;
    REQUIRE_EQ(app_start_context_from_id("test.app.twice", &context_first), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context_first, &id_first), ERROR_NONE);
    CHECK(wait_for_state(id_first, APP_INSTANCE_STATE_ACTIVE, 1000));

    uint32_t id_second = 0;
    AppStartContext context_second;
    REQUIRE_EQ(app_start_context_from_id("test.app.twice", &context_second), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context_second, &id_second), ERROR_NONE);
    CHECK(wait_for_state(id_second, APP_INSTANCE_STATE_ACTIVE, 1000));

    CHECK_NE(id_first, id_second);
    CHECK_EQ(app_manager_get_state(id_first), APP_INSTANCE_STATE_ACTIVE);

    app_manager_stop(id_first);
    app_manager_stop(id_second);
    app_manager_remove("test.app.twice");
}

TEST_CASE("app_manager_get_state returns STOPPED for an unknown instance id") {
    CHECK_EQ(app_manager_get_state(999999), APP_INSTANCE_STATE_STOPPED);
}

TEST_CASE("app_start_with_parameters deep-copies argv before the app instance receives it") {
    ensure_fake_loader_registered();

    AppManifest manifest { "test.app.args", "Test App Args", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    uint32_t instance_id = 0;
    arguments_stashed.store(false, std::memory_order_relaxed);
    {
        // Caller's argv is stack-local and goes out of scope immediately after this block -
        // proves app-module made its own copy rather than aliasing the caller's strings.
        std::string ssid = "MyNetwork";
        std::string password = "hunter2";
        const char* argv[] = { ssid.c_str(), password.c_str() };
        AppStartContext context;
        REQUIRE_EQ(app_start_context_from_id("test.app.args", &context), ERROR_NONE);
        app_start_context_set_arguments_ext(&context, 2, argv);
        REQUIRE_EQ(app_start_with_context(&context, &instance_id), ERROR_NONE);
    }
    CHECK(wait_for_state(instance_id, APP_INSTANCE_STATE_ACTIVE, 1000));
    REQUIRE(wait_for_arguments_stashed(1000));

    REQUIRE_EQ(last_received_argc, 2);
    REQUIRE_EQ(last_received_argv.size(), 2u);
    CHECK_EQ(last_received_argv[0], "MyNetwork");
    CHECK_EQ(last_received_argv[1], "hunter2");

    app_manager_stop(instance_id);
    app_manager_remove("test.app.args");
}

TEST_CASE("app_manager_add rejects a duplicate id") {
    AppManifest manifest { "test.app.dup", "Test App Dup", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);
    CHECK_EQ(app_manager_add(&manifest), ERROR_INVALID_ARGUMENT);
    app_manager_remove("test.app.dup");
}

TEST_CASE("app_manager_for_each_manifest visits every registered manifest, including newly added ones") {
    AppManifest manifest_x { "test.app.foreach.x", "X", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    AppManifest manifest_y { "test.app.foreach.y", "Y", APP_CATEGORY_SETTINGS, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest_x), ERROR_NONE);
    REQUIRE_EQ(app_manager_add(&manifest_y), ERROR_NONE);

    std::vector<std::string> seen_ids;
    app_manager_for_each_manifest([](const AppManifest* manifest, void* context) {
        static_cast<std::vector<std::string>*>(context)->emplace_back(manifest->id);
    }, &seen_ids);

    CHECK(std::ranges::find(seen_ids, "test.app.foreach.x") != seen_ids.end());
    CHECK(std::ranges::find(seen_ids, "test.app.foreach.y") != seen_ids.end());

    app_manager_remove("test.app.foreach.x");
    app_manager_remove("test.app.foreach.y");

    seen_ids.clear();
    app_manager_for_each_manifest([](const AppManifest* manifest, void* context) {
        static_cast<std::vector<std::string>*>(context)->emplace_back(manifest->id);
    }, &seen_ids);
    CHECK(std::ranges::find(seen_ids, "test.app.foreach.x") == seen_ids.end());
}

TEST_CASE("app_start fails for an unregistered manifest id") {
    uint32_t instance_id = 0;
    AppStartContext context;
    CHECK_EQ(app_start_context_from_id("test.app.nonexistent", &context), ERROR_NOT_FOUND);
}

TEST_CASE("app_start runs an APP_LOCATION_MEMORY app via its function pointer, through the real internal loader") {
    ensure_memory_loader_registered();

    AppManifest manifest {
        "test.app.memory",
        "Test App Memory",
        APP_CATEGORY_USER,
        { APP_LOCATION_MEMORY, reinterpret_cast<void*>(fake_app_main) }
    };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    uint32_t instance_id = 0;
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.memory", &context), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context, &instance_id), ERROR_NONE);
    CHECK(wait_for_state(instance_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    CHECK_EQ(app_manager_stop(instance_id), ERROR_NONE);
    CHECK_EQ(app_manager_get_state(instance_id), APP_INSTANCE_STATE_STOPPED);

    app_manager_remove("test.app.memory");
}

TEST_CASE("app_start_for_result delivers APP_EVENT_RESULT to the parent, which stays Active throughout") {
    ensure_fake_loader_registered();

    AppManifest parent_manifest { "test.app.parent", "Parent", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    AppManifest child_manifest { "test.app.child", "Child", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&parent_manifest), ERROR_NONE);
    REQUIRE_EQ(app_manager_add(&child_manifest), ERROR_NONE);

    uint32_t parent_id = 0;
    AppStartContext parent_context;
    REQUIRE_EQ(app_start_context_from_id("test.app.parent", &parent_context), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&parent_context, &parent_id), ERROR_NONE);
    CHECK(wait_for_state(parent_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    TaskEventGroup parent_event_group {};
    task_event_group_construct(&parent_event_group);

    AppEventSubscription parent_sub {};
    REQUIRE_EQ(app_event_subscribe_with_app_id(&parent_sub, &parent_event_group, parent_id), ERROR_NONE);

    const char* argv[] = { "42" };
    uint32_t child_id = 0;
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.child", &context), ERROR_NONE);
    app_start_context_set_arguments_ext(&context, 1, argv);
    app_start_context_set_parent(&context, parent_id);
    REQUIRE_EQ(app_start_with_context(&context, &child_id), ERROR_NONE);

    // Launching a modal child never touches the parent's own task/state.
    CHECK_EQ(app_manager_get_state(parent_id), APP_INSTANCE_STATE_ACTIVE);

    REQUIRE_EQ(task_event_group_wait(&parent_event_group, parent_sub.bit, false, nullptr, pdMS_TO_TICKS(2000)), ERROR_NONE);
    AppEvent event {};
    REQUIRE_EQ(app_event_poll(&parent_sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, APP_EVENT_RESULT);
    CHECK_EQ(event.result.launch_id, child_id);
    CHECK_EQ(event.result.result, 42);

    app_event_unsubscribe(&parent_sub);
    task_event_group_destruct(&parent_event_group);
    app_manager_stop(child_id);
    app_manager_stop(parent_id);
    app_manager_remove("test.app.parent");
    app_manager_remove("test.app.child");
}

TEST_CASE("app_start_for_result delivers the child's own return value as the result") {
    ensure_fake_loader_registered();

    AppManifest parent_manifest { "test.app.parent2", "Parent2", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    AppManifest child_manifest { "test.app.child2", "Child2", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&parent_manifest), ERROR_NONE);
    REQUIRE_EQ(app_manager_add(&child_manifest), ERROR_NONE);

    uint32_t parent_id = 0;
    AppStartContext parent_context;
    REQUIRE_EQ(app_start_context_from_id("test.app.parent2", &parent_context), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&parent_context, &parent_id), ERROR_NONE);
    CHECK(wait_for_state(parent_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    TaskEventGroup parent_event_group {};
    task_event_group_construct(&parent_event_group);

    AppEventSubscription parent_sub {};
    REQUIRE_EQ(app_event_subscribe_with_app_id(&parent_sub, &parent_event_group, parent_id), ERROR_NONE);

    uint32_t child_id = 0;
    // No parameters - fake_run falls through to its normal CLOSE loop instead of acting as a
    // dialog.
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.child2", &context), ERROR_NONE);
    app_start_context_set_parent(&context, parent_id);
    REQUIRE_EQ(app_start_with_context(&context, &child_id), ERROR_NONE);
    CHECK(wait_for_state(child_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    app_manager_stop(child_id); // force-close

    REQUIRE_EQ(task_event_group_wait(&parent_event_group, parent_sub.bit, false, nullptr, pdMS_TO_TICKS(2000)), ERROR_NONE);
    AppEvent event {};
    REQUIRE_EQ(app_event_poll(&parent_sub, &event), ERROR_NONE);
    CHECK_EQ(event.type, APP_EVENT_RESULT);
    CHECK_EQ(event.result.launch_id, child_id);
    CHECK_EQ(event.result.result, 0); // fake_run's CLOSE loop always returns 0

    app_event_unsubscribe(&parent_sub);
    task_event_group_destruct(&parent_event_group);
    app_manager_stop(parent_id);
    app_manager_remove("test.app.parent2");
    app_manager_remove("test.app.child2");
}

TEST_CASE("app_start honors a custom AppManifest::stack.depth") {
    ensure_fake_loader_registered();

    AppManifest manifest { "test.app.stack.custom", "Stack Custom", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    manifest.stack.depth = 4096;
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    uint32_t instance_id = 0;
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.stack.custom", &context), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context, &instance_id), ERROR_NONE);
    CHECK(wait_for_state(instance_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    CHECK_EQ(app_manager_stop(instance_id), ERROR_NONE);
    CHECK_EQ(app_manager_get_state(instance_id), APP_INSTANCE_STATE_STOPPED);

    app_manager_remove("test.app.stack.custom");
}

TEST_CASE("app_start still works when AppManifest::stack is left at its zero-value default") {
    ensure_fake_loader_registered();

    // stack.depth == 0 - app_scheduler_start() must fall back to its own default stack depth
    // rather than fail or create a zero-sized stack.
    AppManifest manifest { "test.app.stack.default", "Stack Default", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(manifest.stack.depth, 0);
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    uint32_t instance_id = 0;
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.app.stack.default", &context), ERROR_NONE);
    REQUIRE_EQ(app_start_with_context(&context, &instance_id), ERROR_NONE);
    CHECK(wait_for_state(instance_id, APP_INSTANCE_STATE_ACTIVE, 1000));

    CHECK_EQ(app_manager_stop(instance_id), ERROR_NONE);
    CHECK_EQ(app_manager_get_state(instance_id), APP_INSTANCE_STATE_STOPPED);

    app_manager_remove("test.app.stack.default");
}

TEST_CASE("a package can't register an app id that another package has") {
    PackageManifest first {};
    strcpy(first.id, "test.owner.first");
    PackageManifest second {};
    strcpy(second.id, "test.owner.second");
    const char* const app_ids[] = { "test.owner.app" };
    REQUIRE_EQ(app_manager_add_package(&first, app_ids, 1), ERROR_NONE);

    CHECK_EQ(app_manager_add_package(&second, app_ids, 1), ERROR_ALREADY_EXISTS);
    PackageSummary summary;
    CHECK_NE(app_manager_find_package("test.owner.second", &summary), ERROR_NONE);

    // The package itself can register again, e.g. when it is replaced
    REQUIRE_EQ(app_manager_remove_package("test.owner.first"), ERROR_NONE);
    CHECK_EQ(app_manager_add_package(&first, app_ids, 1), ERROR_NONE);
    CHECK_EQ(app_manager_add_package(&second, app_ids, 1), ERROR_ALREADY_EXISTS);

    app_manager_remove_package("test.owner.first");
}

TEST_CASE("package listeners are called when a package is added or removed") {
    static int calls;
    calls = 0;
    auto listener = [](void* context) { (*static_cast<int*>(context))++; };
    REQUIRE_EQ(app_manager_add_package_listener(listener, &calls), ERROR_NONE);
    CHECK_EQ(app_manager_add_package_listener(listener, &calls), ERROR_ALREADY_EXISTS);

    PackageManifest package {};
    strcpy(package.id, "test.listener.package");
    const char* const app_ids[] = { "test.listener.app" };
    REQUIRE_EQ(app_manager_add_package(&package, app_ids, 1), ERROR_NONE);
    CHECK_EQ(calls, 1);
    // A failed add doesn't notify
    CHECK_EQ(app_manager_add_package(&package, app_ids, 1), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(calls, 1);
    // The Launcher shows the apps of the package differently
    app_manager_set_package_modules_failed("test.listener.package");
    CHECK_EQ(calls, 2);
    REQUIRE_EQ(app_manager_remove_package("test.listener.package"), ERROR_NONE);
    CHECK_EQ(calls, 3);

    app_manager_remove_package_listener(listener, &calls);
    REQUIRE_EQ(app_manager_add_package(&package, app_ids, 1), ERROR_NONE);
    CHECK_EQ(calls, 3);
    app_manager_remove_package("test.listener.package");
}

TEST_CASE("app_paths_get_install_directory resolves the directory of the registered binary") {
    AppManifest manifest { "test.paths.app", "Test Paths", APP_CATEGORY_USER, { APP_LOCATION_PATH, const_cast<char*>("/custom/root/mypackage/bin/linux-x86_64/app.so") } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    char path[128];
    CHECK_EQ(app_paths_get_install_directory("test.paths.app", path, sizeof(path)), ERROR_NONE);
    CHECK_EQ(std::string(path), "/custom/root/mypackage");
    CHECK_EQ(app_paths_get_assets_directory("test.paths.app", path, sizeof(path)), ERROR_NONE);
    CHECK_EQ(std::string(path), "/custom/root/mypackage/assets");

    char tiny[8];
    CHECK_EQ(app_paths_get_install_directory("test.paths.app", tiny, sizeof(tiny)), ERROR_BUFFER_OVERFLOW);
    CHECK_EQ(app_paths_get_install_directory("test.paths.unknown", path, sizeof(path)), ERROR_NOT_FOUND);
    app_manager_remove("test.paths.app");

    AppManifest builtIn { "test.paths.builtin", "Test Builtin", APP_CATEGORY_USER, { APP_LOCATION_MEMORY, nullptr } };
    REQUIRE_EQ(app_manager_add(&builtIn), ERROR_NONE);
    CHECK_EQ(app_paths_get_install_directory("test.paths.builtin", path, sizeof(path)), ERROR_NOT_FOUND);
    app_manager_remove("test.paths.builtin");
}

TEST_CASE("a package listener can remove itself while it is called") {
    static int calls;
    calls = 0;
    static auto listener = [](void* context) {
        (*static_cast<int*>(context))++;
        app_manager_remove_package_listener([](void* context) { (*static_cast<int*>(context))++; }, nullptr);
    };
    // The removal inside the callback doesn't match this listener, so it must neither deadlock nor remove it
    REQUIRE_EQ(app_manager_add_package_listener(listener, &calls), ERROR_NONE);
    PackageManifest package {};
    strcpy(package.id, "test.selfremove.package");
    const char* const app_ids[] = { "test.selfremove.app" };
    REQUIRE_EQ(app_manager_add_package(&package, app_ids, 1), ERROR_NONE);
    CHECK_EQ(calls, 1);
    app_manager_remove_package_listener(listener, &calls);
    app_manager_remove_package("test.selfremove.package");
    CHECK_EQ(calls, 1);
}

namespace {

struct ListenerWaitState {
    std::atomic<bool> inCallback { false };
    std::atomic<bool> release { false };
    std::atomic<bool> callbackDone { false };
    std::atomic<bool> removed { false };
    PackageManifest package {};
    const char* const* appIds = nullptr;
};

void blockingListener(void* context) {
    auto* state = static_cast<ListenerWaitState*>(context);
    state->inCallback = true;
    while (!state->release) delay_millis(1);
    state->callbackDone = true;
}

} // namespace

TEST_CASE("removing a package listener waits for a notification that is running") {
    static ListenerWaitState state;
    state.inCallback = false;
    state.release = false;
    state.callbackDone = false;
    state.removed = false;
    strcpy(state.package.id, "test.waitremove.package");
    static const char* const app_ids[] = { "test.waitremove.app" };
    state.appIds = app_ids;
    REQUIRE_EQ(app_manager_add_package_listener(blockingListener, &state), ERROR_NONE);

    // The notification runs on the thread that adds the package
    auto* notifier = thread_alloc_full("listener-notifier", 4096, [](void*) -> int32_t {
        app_manager_add_package(&state.package, state.appIds, 1);
        return 0;
    }, nullptr, -1);
    REQUIRE_EQ(thread_start(notifier), ERROR_NONE);
    while (!state.inCallback) delay_millis(1);

    auto* remover = thread_alloc_full("listener-remover", 4096, [](void*) -> int32_t {
        app_manager_remove_package_listener(blockingListener, &state);
        state.removed = true;
        return 0;
    }, nullptr, -1);
    REQUIRE_EQ(thread_start(remover), ERROR_NONE);
    delay_millis(50);
    // The callback still runs, so the removal must not have returned
    CHECK_FALSE(state.removed);

    state.release = true;
    CHECK_EQ(thread_join(remover, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
    CHECK_EQ(thread_join(notifier, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
    thread_free(remover);
    thread_free(notifier);
    CHECK(state.callbackDone);
    CHECK(state.removed);
    app_manager_remove_package("test.waitremove.package");
}

namespace {

struct RemovedListenerState {
    bool contextReleased = false;
    bool calledAfterRelease = false;
    int callsB = 0;
};

RemovedListenerState removedListenerState;

void removedListenerB(void* context) {
    auto* state = static_cast<RemovedListenerState*>(context);
    state->callsB++;
    if (state->contextReleased) {
        state->calledAfterRelease = true;
    }
}

// Removes listener B before B's turn and then releases its context
void removingListenerA(void* context) {
    auto* state = static_cast<RemovedListenerState*>(context);
    app_manager_remove_package_listener(removedListenerB, state);
    state->contextReleased = true;
}

} // namespace

TEST_CASE("a package listener that another listener removed during a notification is not called") {
    removedListenerState = {};
    // Notified in registration order: A runs before B
    REQUIRE_EQ(app_manager_add_package_listener(removingListenerA, &removedListenerState), ERROR_NONE);
    REQUIRE_EQ(app_manager_add_package_listener(removedListenerB, &removedListenerState), ERROR_NONE);

    PackageManifest package {};
    strcpy(package.id, "test.removedlistener.package");
    const char* const app_ids[] = { "test.removedlistener.app" };
    REQUIRE_EQ(app_manager_add_package(&package, app_ids, 1), ERROR_NONE);

    CHECK_EQ(removedListenerState.callsB, 0);
    CHECK_FALSE(removedListenerState.calledAfterRelease);
    app_manager_remove_package_listener(removingListenerA, &removedListenerState);
    app_manager_remove_package("test.removedlistener.package");
}

namespace {

struct SelfRemovingListenerState {
    int calls = 0;
};

SelfRemovingListenerState selfRemovingListenerState;

void selfRemovingListener(void* context) {
    static_cast<SelfRemovingListenerState*>(context)->calls++;
    app_manager_remove_package_listener(selfRemovingListener, context);
}

} // namespace

TEST_CASE("a package listener that removes itself is not called again") {
    selfRemovingListenerState = {};
    REQUIRE_EQ(app_manager_add_package_listener(selfRemovingListener, &selfRemovingListenerState), ERROR_NONE);

    PackageManifest package {};
    strcpy(package.id, "test.selfremoving.package");
    const char* const app_ids[] = { "test.selfremoving.app" };
    REQUIRE_EQ(app_manager_add_package(&package, app_ids, 1), ERROR_NONE);
    CHECK_EQ(selfRemovingListenerState.calls, 1);

    // The next notification must not reach the listener
    REQUIRE_EQ(app_manager_remove_package("test.selfremoving.package"), ERROR_NONE);
    CHECK_EQ(selfRemovingListenerState.calls, 1);

    // It is not registered anymore, so registering it again works
    CHECK_EQ(app_manager_add_package_listener(selfRemovingListener, &selfRemovingListenerState), ERROR_NONE);
    app_manager_remove_package_listener(selfRemovingListener, &selfRemovingListenerState);
}

TEST_CASE("app_manager_find_file_handler finds the app that handles an extension") {
    AppManifest viewer { "test.handler.viewer", "Viewer", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    AppManifest editor { "test.handler.editor", "Editor", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&viewer), ERROR_NONE);
    REQUIRE_EQ(app_manager_add(&editor), ERROR_NONE);

    CHECK_EQ(app_manager_set_file_extensions("test.handler.missing", "lua"), ERROR_NOT_FOUND);
    CHECK_EQ(app_manager_set_file_extensions("test.handler.viewer", ","), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(app_manager_set_file_extensions("test.handler.viewer", ".lua"), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(app_manager_set_file_extensions("test.handler.viewer", "lua,"), ERROR_INVALID_ARGUMENT);
    REQUIRE_EQ(app_manager_set_file_extensions("test.handler.viewer", "lua,txt,c"), ERROR_NONE);

    AppId found {};
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.LUA", &found), ERROR_NONE);
    CHECK_EQ(std::string(found), "test.handler.viewer");
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.txt", &found), ERROR_NONE);
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.c", &found), ERROR_NONE);
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello", &found), ERROR_NOT_FOUND);
    CHECK_EQ(app_manager_find_file_handler("/sdcard.lua/hello", &found), ERROR_NOT_FOUND);
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.png", &found), ERROR_NOT_FOUND);
    // Part of a listed extension doesn't match
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.lu", &found), ERROR_NOT_FOUND);
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.cc", &found), ERROR_NOT_FOUND);
    CHECK_EQ(app_manager_find_file_handler("/sdcard/hello.", &found), ERROR_NOT_FOUND);

    // Setting the extensions again replaces them
    REQUIRE_EQ(app_manager_set_file_extensions("test.handler.viewer", "lua"), ERROR_NONE);
    CHECK_EQ(app_manager_find_file_handler("hello.txt", &found), ERROR_NOT_FOUND);

    // The lowest app id wins, and the other handler takes over when it is removed
    REQUIRE_EQ(app_manager_set_file_extensions("test.handler.editor", "md,lua"), ERROR_NONE);
    CHECK_EQ(app_manager_find_file_handler("hello.lua", &found), ERROR_NONE);
    CHECK_EQ(std::string(found), "test.handler.editor");
    app_manager_remove("test.handler.editor");
    CHECK_EQ(app_manager_find_file_handler("hello.lua", &found), ERROR_NONE);
    CHECK_EQ(std::string(found), "test.handler.viewer");

    // An empty list removes the extensions
    REQUIRE_EQ(app_manager_set_file_extensions("test.handler.viewer", ""), ERROR_NONE);
    CHECK_EQ(app_manager_find_file_handler("hello.lua", &found), ERROR_NOT_FOUND);

    REQUIRE_EQ(app_manager_set_file_extensions("test.handler.viewer", "lua"), ERROR_NONE);
    app_manager_remove("test.handler.viewer");
    CHECK_EQ(app_manager_find_file_handler("hello.lua", &found), ERROR_NOT_FOUND);
}

TEST_CASE("app_start_file starts the handler with the file as its argument") {
    ensure_fake_loader_registered();

    AppManifest runner { "test.handler.runner", "Runner", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&runner), ERROR_NONE);
    REQUIRE_EQ(app_manager_set_file_extensions("test.handler.runner", "lua"), ERROR_NONE);

    AppInstanceId instance_id = 0;
    CHECK_EQ(app_start_file("/sdcard/hello.txt", &instance_id), ERROR_NOT_FOUND);

    arguments_stashed.store(false, std::memory_order_relaxed);
    // fake_run() returns right away when it gets one argument
    REQUIRE_EQ(app_start_file("/sdcard/hello.lua", &instance_id), ERROR_NONE);
    REQUIRE(wait_for_arguments_stashed(1000));
    REQUIRE_EQ(last_received_argc, 1);
    REQUIRE_EQ(last_received_argv.size(), 1u);
    CHECK_EQ(last_received_argv[0], "/sdcard/hello.lua");

    CHECK(wait_for_state(instance_id, APP_INSTANCE_STATE_STOPPED, 1000));
    app_manager_remove("test.handler.runner");
}

TEST_CASE("app_manager_get_app_id resolves an instance to its manifest id") {
    ensure_fake_loader_registered();

    AppManifest manifest { "test.instance.id", "Instance Id", APP_CATEGORY_USER, { APP_LOCATION_PATH, nullptr } };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);

    AppInstanceId instance_id = 0;
    REQUIRE_EQ(app_start("test.instance.id", 0, nullptr, &instance_id), ERROR_NONE);

    AppId app_id {};
    CHECK_EQ(app_manager_get_app_id(instance_id, app_id, sizeof(app_id)), ERROR_NONE);
    CHECK_EQ(std::string(app_id), "test.instance.id");

    // Unknown instances and too-small buffers fail without writing a partial id
    CHECK_EQ(app_manager_get_app_id(0, app_id, sizeof(app_id)), ERROR_NOT_FOUND);
    char tiny[4] = {};
    CHECK_EQ(app_manager_get_app_id(instance_id, tiny, sizeof(tiny)), ERROR_BUFFER_OVERFLOW);
    CHECK_EQ(tiny[0], '\0');

    CHECK_EQ(app_manager_stop(instance_id), ERROR_NONE);
    app_manager_remove("test.instance.id");
}
