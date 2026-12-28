// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/loader.h>
#include <app/manager.h>
#include <app/resources.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <lvgl_window_manager/window_manager.h>

#include <service/manager.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/delay.h>
#include <tactility/event.h>
#include <tactility/module.h>

#include <atomic>

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

extern Module lvgl_module;

namespace {

// Far above any id the ledger hands out during these tests
constexpr AppInstanceId OTHER_APP = 0x7FFF0001;

std::atomic<bool> display_ready { false };
std::atomic<bool> app_ended { false };
std::atomic<int> calls_after_end { 0 };
std::atomic<int> timer_calls { 0 };
std::atomic<int> other_builds { 0 };
std::atomic<bool> exit_was_blocked { false };

void create_app_widgets(lv_obj_t*, void*) {
    calls_after_end += app_ended ? 1 : 0;
}

void destroy_app_widgets(void*) {
    calls_after_end += app_ended ? 1 : 0;
}

void create_other_widgets(lv_obj_t*, void*) {
    other_builds++;
}

void on_app_timer(lv_timer_t*) {
    timer_calls++;
}

void exit_from_window(lv_obj_t*, void*) {
    app_scheduler_exit_current(1);
    exit_was_blocked = true;
}

// A loader that says that only the timer callback is code of the app
error_t fake_load(AppLocation location, void** out_runtime) {
    *out_runtime = location.location;
    return ERROR_NONE;
}

int32_t fake_run(void* runtime, uint32_t, int argc, char* argv[]) {
    return reinterpret_cast<AppMainFn>(runtime)(argc, argv);
}

void fake_unload(void*) {
}

void fake_get_code_range(void*, CodeRange* out_range) {
    const auto start = reinterpret_cast<uintptr_t>(on_app_timer);
    *out_range = { start, start + 1 };
}

AppLoaderApi fake_loader_api = {
    .load = fake_load,
    .run = fake_run,
    .unload = fake_unload,
    .is_executable = nullptr,
    .get_module = nullptr,
    .get_code_range = fake_get_code_range,
};

ServiceManifest fake_loader_manifest = {
    .id = APP_LOADER_PATH_SERVICE_ID,
    .create_service = [](const ServiceManifest*) -> void* { return &fake_loader_api; },
    .destroy_service = [](const ServiceManifest*, void*) {},
    .on_start = nullptr,
    .on_stop = nullptr,
};

/** The timers of an app that ended have its instance id as user data until they are deleted */
size_t count_stopped_timers(AppInstanceId id) {
    size_t count = 0;
    lvgl_lock();
    for (lv_timer_t* timer = lv_timer_get_next(nullptr); timer != nullptr; timer = lv_timer_get_next(timer)) {
        count += lv_timer_get_user_data(timer) == reinterpret_cast<void*>(static_cast<uintptr_t>(id)) ? 1 : 0;
    }
    lvgl_unlock();
    return count;
}

struct Fixture {
    Fixture() {
        display_ready = false;
        lvgl_module_configure({
            .on_start = [] { display_ready = lv_display_create(320, 240) != nullptr; },
            .on_stop = nullptr,
            .task_priority = 1,
            .task_stack_size = 8192,
        });
        REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
        for (int waited = 0; !display_ready && waited < 5000; waited++) {
            delay_millis(1);
        }
        REQUIRE_EQ(window_manager_start(), ERROR_NONE);
        if (service_manager_find_instance(APP_LOADER_PATH_SERVICE_ID) == nullptr) {
            service_manager_add(&fake_loader_manifest, /*auto_start=*/true);
        }
        app_ended = false;
        calls_after_end = 0;
        timer_calls = 0;
        other_builds = 0;
    }

    ~Fixture() {
        window_manager_stop();
        delay_millis(20);
        lvgl_module.stop();
    }

    AppInstanceId run(AppMainFn main) {
        AppManifest manifest { "test.wm.end", "End", APP_CATEGORY_USER, { APP_LOCATION_PATH, reinterpret_cast<void*>(main) } };
        REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);
        AppStartContext context;
        REQUIRE_EQ(app_start_context_from_id("test.wm.end", &context), ERROR_NONE);
        AppInstanceId id = 0;
        REQUIRE_EQ(app_start_with_context(&context, &id), ERROR_NONE);
        for (int waited = 0; app_manager_get_state(id) != APP_INSTANCE_STATE_STOPPED && waited < 5000; waited++) {
            delay_millis(1);
        }
        CHECK_EQ(app_manager_get_state(id), APP_INSTANCE_STATE_STOPPED);
        app_manager_remove("test.wm.end");
        return id;
    }
};

bool can_lock_lvgl() {
    if (!lvgl_try_lock(pdMS_TO_TICKS(1000))) {
        return false;
    }
    lvgl_unlock();
    return true;
}

} // namespace

TEST_CASE("the windows, overlay and LVGL timers of an app that exits are removed") {
    Fixture fixture;
    static WindowId other_window;
    const AppInstanceId id = fixture.run([](int, char*[]) -> int32_t {
        const AppInstanceId id = app_scheduler_current_app_id();
        window_manager_create_ext(id, create_app_widgets, destroy_app_widgets, nullptr);
        other_window = window_manager_create(OTHER_APP, create_other_widgets, nullptr);
        window_manager_create_ext(id, create_app_widgets, destroy_app_widgets, nullptr);
        window_manager_overlay_show(create_app_widgets, destroy_app_widgets, nullptr);
        lvgl_lock();
        lv_timer_create(on_app_timer, 1, nullptr);
        lvgl_unlock();
        while (timer_calls == 0) {
            delay_millis(1);
        }
        app_ended = true;
        app_scheduler_exit_current(0);
        return 0;
    });

    // Neither built nor destroyed again, and the window of the other app is back
    CHECK_EQ(calls_after_end, 0);
    CHECK_EQ(other_builds, 2);
    AppInstanceId topmost = 0;
    CHECK_EQ(window_manager_get_topmost_app(&topmost), ERROR_NONE);
    CHECK_EQ(topmost, OTHER_APP);
    CHECK_EQ(window_manager_get_active_layer(), WINDOW_LAYER_APP);
    const int calls = timer_calls;
    delay_millis(30);
    CHECK_EQ(timer_calls, calls);
    window_manager_remove(other_window);

    // On the simulator, the next start finishes an app that exited
    fixture.run([](int, char*[]) -> int32_t { return 0; });
    CHECK_EQ(count_stopped_timers(id), 0);
}

TEST_CASE("the LVGL timers of an app that returns are deleted") {
    Fixture fixture;
    const AppInstanceId id = fixture.run([](int, char*[]) -> int32_t {
        lvgl_lock();
        lv_timer_create(on_app_timer, 1, nullptr);
        lvgl_unlock();
        return 0;
    });
    CHECK_EQ(count_stopped_timers(id), 0);
    const int calls = timer_calls;
    delay_millis(30);
    CHECK_EQ(timer_calls, calls);
}

TEST_CASE("an app that ends while it holds the LVGL lock releases it") {
    Fixture fixture;
    fixture.run([](int, char*[]) -> int32_t {
        lvgl_lock();
        lvgl_lock();
        CHECK(lvgl_try_lock(1));
        app_scheduler_exit_current(0);
        return 0;
    });
    CHECK(can_lock_lvgl());
    CHECK_FALSE(lvgl_unlock_all());
}

TEST_CASE("an app can't exit from a function that the window manager calls") {
    Fixture fixture;
    exit_was_blocked = false;
    fixture.run([](int, char*[]) -> int32_t {
        const WindowId window = window_manager_create(app_scheduler_current_app_id(), exit_from_window, nullptr);
        window_manager_remove(window);
        return 0;
    });
    CHECK(exit_was_blocked);
    CHECK(can_lock_lvgl());
    const WindowId window = window_manager_create(OTHER_APP, create_other_widgets, nullptr);
    CHECK_NE(window, 0);
    window_manager_remove(window);
}

TEST_CASE("the functions of a window run for its app when another app closes the window above it") {
    Fixture fixture;
    static std::atomic<AppInstanceId> created_for;
    static std::atomic<AppInstanceId> destroyed_for;
    static std::atomic<AppInstanceId> deleted_for;
    static std::atomic<AppInstanceId> cover_app;
    const AppInstanceId id = fixture.run([](int, char*[]) -> int32_t {
        const WindowId window = window_manager_create_ext(
            app_scheduler_current_app_id(),
            [](lv_obj_t* root, void*) {
                created_for = app_resources_current_app();
                lv_obj_add_event_cb(root, [](lv_event_t*) { deleted_for = app_resources_current_app(); }, LV_EVENT_DELETE, nullptr);
            },
            [](void*) { destroyed_for = app_resources_current_app(); },
            nullptr
        );
        created_for = 0;
        AppManifest manifest { "test.wm.cover", "Cover", APP_CATEGORY_USER, { APP_LOCATION_PATH, reinterpret_cast<void*>(+[](int, char*[]) -> int32_t {
            const WindowId window = window_manager_create(app_scheduler_current_app_id(), create_other_widgets, nullptr);
            window_manager_remove(window);
            cover_app = app_resources_current_app();
            return 0;
        }) } };
        CHECK_EQ(app_manager_add(&manifest), ERROR_NONE);
        AppStartContext context;
        CHECK_EQ(app_start_context_from_id("test.wm.cover", &context), ERROR_NONE);
        AppInstanceId cover = 0;
        CHECK_EQ(app_start_with_context(&context, &cover), ERROR_NONE);
        for (int waited = 0; app_manager_get_state(cover) != APP_INSTANCE_STATE_STOPPED && waited < 5000; waited++) {
            delay_millis(1);
        }
        CHECK_EQ(cover_app, cover);
        app_manager_remove("test.wm.cover");
        // The other app covered the window, which deleted its widgets
        CHECK_EQ(destroyed_for, app_scheduler_current_app_id());
        CHECK_EQ(deleted_for, app_scheduler_current_app_id());
        window_manager_remove(window);
        return 0;
    });
    CHECK_EQ(created_for, id);
    CHECK_EQ(destroyed_for, id);
}

TEST_CASE("the widgets of each app are deleted for that app when the window manager stops") {
    Fixture fixture;
    static std::atomic<AppInstanceId> overlay_deleted_for;
    static std::atomic<AppInstanceId> window_deleted_for;
    overlay_deleted_for = 0;
    window_deleted_for = OTHER_APP;
    const AppInstanceId id = fixture.run([](int, char*[]) -> int32_t {
        const WindowId window = window_manager_create(OTHER_APP, [](lv_obj_t* root, void*) {
            lv_obj_add_event_cb(root, [](lv_event_t*) { window_deleted_for = app_resources_current_app(); }, LV_EVENT_DELETE, nullptr);
        }, nullptr);
        window_manager_overlay_show([](lv_obj_t* root, void*) {
            lv_obj_add_event_cb(root, [](lv_event_t*) { overlay_deleted_for = app_resources_current_app(); }, LV_EVENT_DELETE, nullptr);
        }, nullptr, nullptr);
        window_manager_stop();
        CHECK_EQ(window_manager_start(), ERROR_NONE);
        window_manager_remove(window);
        return 0;
    });
    CHECK_EQ(overlay_deleted_for, id);
    // OTHER_APP isn't running, so it has no resources of its own
    CHECK_EQ(window_deleted_for, 0);
}

// region window_manager_open()

namespace {

/** Waits until the group is signaled */
bool wait_signal(TaskEventGroup& group) {
    return task_event_group_wait_any(&group, nullptr, pdMS_TO_TICKS(2000)) == ERROR_NONE;
}

bool is_display_held() {
    lvgl_lock();
    const bool held = !lv_display_is_invalidation_enabled(lv_display_get_default());
    lvgl_unlock();
    return held;
}

struct OpenWindow {
    TaskEventGroup group {};
    WindowId id = 0;
    EventSubscription* events = nullptr;

    OpenWindow() {
        task_event_group_construct(&group);
        REQUIRE_EQ(window_manager_open(OTHER_APP, &group, &id, &events), ERROR_NONE);
    }

    ~OpenWindow() {
        window_manager_close(id);
        task_event_group_destruct(&group);
    }
};

} // namespace

TEST_CASE("an app builds the window that it opened, again after it was covered") {
    Fixture fixture;
    OpenWindow window;
    REQUIRE(wait_signal(window.group));
    WindowEvent event {};
    REQUIRE_EQ(event_poll(window.events, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.type, WINDOW_EVENT_SHOWN);
    CHECK_EQ(event.window, window.id);

    CHECK_EQ(window_manager_get_state(window.id), WINDOW_STATE_REVOKED);
    WindowContent content {};
    REQUIRE(window_manager_begin(window.id, &content));
    CHECK_EQ(window_manager_get_state(window.id), WINDOW_STATE_GRANTED);
    CHECK(content.is_new);
    CHECK_EQ(lv_obj_get_child_count(content.root), 0);
    lv_label_create(content.root);
    window_manager_end(window.id);

    REQUIRE(window_manager_begin(window.id, &content));
    CHECK_FALSE(content.is_new);
    CHECK_EQ(lv_obj_get_child_count(content.root), 1);
    window_manager_end(window.id);
    CHECK_FALSE(lvgl_unlock_all());

    const WindowId cover = window_manager_create(OTHER_APP, create_other_widgets, nullptr);
    REQUIRE(wait_signal(window.group));
    REQUIRE_EQ(event_poll(window.events, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.type, WINDOW_EVENT_HIDDEN);
    CHECK_FALSE(window_manager_begin(window.id, &content));
    CHECK_FALSE(lvgl_unlock_all());

    window_manager_remove(cover);
    REQUIRE(wait_signal(window.group));
    CHECK_EQ(window_manager_get_state(window.id), WINDOW_STATE_REVOKED);
    REQUIRE(window_manager_begin(window.id, &content));
    CHECK(content.is_new);
    CHECK_EQ(lv_obj_get_child_count(content.root), 0);
    window_manager_end(window.id);
}

TEST_CASE("a window is only granted while its widgets exist or are being built") {
    Fixture fixture;
    static WindowId window;
    static WindowState state_while_built;
    static WindowState state_before_rebuild;
    window = 0;
    const WindowCreateWidgetsFn create_widgets = [](lv_obj_t*, void*) { state_while_built = window_manager_get_state(window); };
    window = window_manager_create(OTHER_APP, create_widgets, nullptr);
    CHECK_EQ(window_manager_get_state(window), WINDOW_STATE_GRANTED);

    // Runs when the cover is gone from the stack and the window isn't built yet
    const WindowDestroyWidgetsFn destroy_cover = [](void*) { state_before_rebuild = window_manager_get_state(window); };
    const WindowId cover = window_manager_create_ext(OTHER_APP, create_other_widgets, destroy_cover, nullptr);
    CHECK_EQ(window_manager_get_state(window), WINDOW_STATE_REVOKED);
    state_while_built = WINDOW_STATE_REVOKED;
    state_before_rebuild = WINDOW_STATE_GRANTED;
    window_manager_remove(cover);
    CHECK_EQ(state_before_rebuild, WINDOW_STATE_REVOKED);
    CHECK_EQ(state_while_built, WINDOW_STATE_GRANTED);
    CHECK_EQ(window_manager_get_state(window), WINDOW_STATE_GRANTED);
    window_manager_remove(window);
}

TEST_CASE("the window is new again after the window manager restarted") {
    Fixture fixture;
    OpenWindow window;
    WindowContent content {};
    REQUIRE(window_manager_begin(window.id, &content));
    window_manager_end(window.id);
    REQUIRE_EQ(window_manager_stop(), ERROR_NONE);
    CHECK_FALSE(window_manager_begin(window.id, &content));
    task_event_group_wait_any(&window.group, nullptr, 0);
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    REQUIRE(wait_signal(window.group));
    REQUIRE(window_manager_begin(window.id, &content));
    CHECK(content.is_new);
    window_manager_end(window.id);
}

TEST_CASE("the display keeps its contents until the window is built") {
    Fixture fixture;
    CHECK_FALSE(is_display_held());
    OpenWindow window;
    CHECK(is_display_held());
    WindowContent content {};
    REQUIRE(window_manager_begin(window.id, &content));
    window_manager_end(window.id);
    CHECK_FALSE(is_display_held());

    // A window that isn't built in time is shown empty
    OpenWindow slow;
    CHECK(is_display_held());
    for (int waited = 0; is_display_held() && waited < 5000; waited++) {
        delay_millis(1);
    }
    CHECK_FALSE(is_display_held());

    // A window that the window manager builds ends it too
    OpenWindow covered;
    CHECK(is_display_held());
    const WindowId cover = window_manager_create(OTHER_APP, create_other_widgets, nullptr);
    CHECK_FALSE(is_display_held());
    window_manager_remove(cover);
}

TEST_CASE("an app that ends while it builds its window leaves nothing behind") {
    Fixture fixture;
    lvgl_lock();
    lv_group_t* const group = lv_group_get_default();
    lvgl_unlock();
    OpenWindow below;
    fixture.run([](int, char*[]) -> int32_t {
        TaskEventGroup event_group {};
        task_event_group_construct(&event_group);
        WindowId window = 0;
        CHECK_EQ(window_manager_open(app_scheduler_current_app_id(), &event_group, &window, nullptr), ERROR_NONE);
        WindowContent content {};
        CHECK(window_manager_begin(window, &content));
        lv_label_create(content.root);
        app_scheduler_exit_current(1);
        return 0;
    });
    CHECK(can_lock_lvgl());
    lvgl_lock();
    CHECK_EQ(lv_group_get_default(), group);
    lvgl_unlock();
    // The window below is back, and must be built again
    WindowContent content {};
    REQUIRE(window_manager_begin(below.id, &content));
    CHECK(content.is_new);
    window_manager_end(below.id);
}

TEST_CASE("opening a window reports errors") {
    Fixture fixture;
    TaskEventGroup group {};
    task_event_group_construct(&group);
    WindowId id = 0;
    CHECK_EQ(window_manager_open(0, &group, &id, nullptr), ERROR_INVALID_ARGUMENT);
    window_manager_stop();
    CHECK_EQ(window_manager_open(OTHER_APP, &group, &id, nullptr), ERROR_INVALID_STATE);
    CHECK_EQ(id, 0);
    WindowContent content {};
    CHECK_FALSE(window_manager_begin(id, &content));
    task_event_group_destruct(&group);
}

TEST_CASE("an app that ends while LVGL is stopped has its windows removed") {
    Fixture fixture;
    fixture.run([](int, char*[]) -> int32_t {
        TaskEventGroup event_group {};
        task_event_group_construct(&event_group);
        WindowId window = 0;
        CHECK_EQ(window_manager_open(app_scheduler_current_app_id(), &event_group, &window, nullptr), ERROR_NONE);
        CHECK_NE(window_manager_create(app_scheduler_current_app_id(), create_app_widgets, nullptr), 0);
        CHECK_EQ(window_manager_stop(), ERROR_NONE);
        CHECK_EQ(lvgl_module.stop(), ERROR_NONE);
        return 0;
    });
    app_ended = true;
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    AppInstanceId topmost = 0;
    CHECK_EQ(window_manager_get_topmost_app(&topmost), ERROR_NOT_FOUND);
    CHECK_EQ(calls_after_end, 0);
}

// endregion
