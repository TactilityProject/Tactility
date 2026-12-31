// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/loader.h>
#include <app/manager.h>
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

extern Module lvgl_module;
extern ServiceManifest app_internal_loader_service_manifest;

namespace {

constexpr AppInstanceId FIRST_APP = 0x7FFF0001;
constexpr AppInstanceId SECOND_APP = 0x7FFF0002;

std::atomic<bool> display_ready { false };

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
    }

    ~Fixture() {
        window_manager_stop();
        delay_millis(20);
        lvgl_module.stop();
    }
};

struct TestWindow {
    TaskEventGroup group {};
    WindowId id = 0;
    EventSubscription* events = nullptr;

    explicit TestWindow(AppInstanceId app) {
        task_event_group_construct(&group);
        REQUIRE_EQ(window_manager_open(app, &group, &id, &events), ERROR_NONE);
    }

    ~TestWindow() {
        window_manager_close(id);
        task_event_group_destruct(&group);
    }

    /** @return whether the window is shown. Builds it when it's new. */
    bool build(bool* is_new = nullptr) const {
        WindowContent content {};
        if (!window_manager_begin(id, &content)) {
            return false;
        }
        if (content.is_new) {
            lv_label_create(content.root);
        }
        CHECK_EQ(lv_obj_get_child_count(content.root), 1);
        window_manager_end(id);
        if (is_new != nullptr) {
            *is_new = content.is_new;
        }
        return true;
    }

    /** @return the type of the latest event, or -1 when there's no event */
    int poll() const {
        WindowEvent event {};
        int type = -1;
        while (event_poll(events, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            type = event.type;
        }
        return type;
    }
};

AppInstanceId get_topmost() {
    AppInstanceId topmost = 0;
    window_manager_get_topmost_app(&topmost);
    return topmost;
}

} // namespace

TEST_CASE("a minimized window is built again when it is shown") {
    Fixture fixture;
    const TestWindow first(FIRST_APP);
    const TestWindow second(SECOND_APP);
    REQUIRE(second.build());
    first.poll();
    second.poll();

    REQUIRE_EQ(window_manager_minimize(second.id), ERROR_NONE);
    CHECK_EQ(get_topmost(), FIRST_APP);
    CHECK_EQ(first.poll(), WINDOW_EVENT_SHOWN);
    CHECK_EQ(second.poll(), WINDOW_EVENT_HIDDEN);
    CHECK_EQ(window_manager_get_state(second.id), WINDOW_STATE_REVOKED);
    CHECK_FALSE(second.build());
    CHECK(first.build());

    // Nothing changes when it's minimized already
    CHECK_EQ(window_manager_minimize(second.id), ERROR_NONE);
    CHECK_EQ(first.poll(), -1);
    CHECK_EQ(second.poll(), -1);

    REQUIRE_EQ(window_manager_show(second.id), ERROR_NONE);
    CHECK_EQ(get_topmost(), SECOND_APP);
    CHECK_EQ(first.poll(), WINDOW_EVENT_HIDDEN);
    CHECK_EQ(second.poll(), WINDOW_EVENT_SHOWN);
    CHECK_FALSE(first.build());
    bool is_new = false;
    CHECK(second.build(&is_new));
    CHECK(is_new);
}

TEST_CASE("a covered window can be shown and minimized") {
    Fixture fixture;
    const TestWindow first(FIRST_APP);
    const TestWindow second(SECOND_APP);
    REQUIRE(second.build());

    REQUIRE_EQ(window_manager_show(first.id), ERROR_NONE);
    CHECK_EQ(get_topmost(), FIRST_APP);
    CHECK(first.build());

    // The topmost window keeps its widgets when the one below it is minimized
    first.poll();
    REQUIRE_EQ(window_manager_minimize(second.id), ERROR_NONE);
    CHECK_EQ(first.poll(), -1);
    bool is_new = true;
    CHECK(first.build(&is_new));
    CHECK_FALSE(is_new);

    CHECK_EQ(window_manager_show(first.id), ERROR_NONE);
    CHECK_EQ(first.poll(), -1);
}

TEST_CASE("the last visible window can't be minimized") {
    Fixture fixture;
    const TestWindow first(FIRST_APP);
    CHECK_EQ(window_manager_minimize(first.id), ERROR_INVALID_STATE);
    {
        const TestWindow second(SECOND_APP);
        REQUIRE_EQ(window_manager_minimize(first.id), ERROR_NONE);
        CHECK_EQ(window_manager_minimize(second.id), ERROR_INVALID_STATE);
        CHECK(second.build());
    }
    // The only window that is left is shown, although it was minimized
    CHECK_EQ(get_topmost(), FIRST_APP);
    CHECK(first.build());
}

TEST_CASE("closing a minimized window doesn't change the topmost one") {
    Fixture fixture;
    const TestWindow first(FIRST_APP);
    {
        const TestWindow second(SECOND_APP);
        REQUIRE_EQ(window_manager_minimize(second.id), ERROR_NONE);
        REQUIRE(first.build());
        first.poll();
    }
    CHECK_EQ(first.poll(), -1);
    bool is_new = true;
    CHECK(first.build(&is_new));
    CHECK_FALSE(is_new);
}

TEST_CASE("minimized windows stay minimized after a restart") {
    Fixture fixture;
    const TestWindow first(FIRST_APP);
    const TestWindow second(SECOND_APP);
    REQUIRE_EQ(window_manager_minimize(second.id), ERROR_NONE);
    REQUIRE_EQ(window_manager_stop(), ERROR_NONE);
    CHECK_EQ(window_manager_show(second.id), ERROR_INVALID_STATE);
    CHECK_EQ(window_manager_minimize(first.id), ERROR_INVALID_STATE);
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    CHECK_FALSE(second.build());
    CHECK(first.build());
    CHECK_EQ(window_manager_show(second.id), ERROR_NONE);
    CHECK(second.build());
}

TEST_CASE("the windows are listed from bottom to top") {
    Fixture fixture;
    CHECK_EQ(window_manager_get_windows(nullptr, 0), 0);
    const TestWindow first(FIRST_APP);
    const TestWindow second(SECOND_APP);
    REQUIRE_EQ(window_manager_show(first.id), ERROR_NONE);
    REQUIRE_EQ(window_manager_minimize(second.id), ERROR_NONE);

    WindowInfo windows[3] {};
    REQUIRE_EQ(window_manager_get_windows(windows, 3), 2);
    CHECK_EQ(windows[0].id, second.id);
    CHECK_EQ(windows[0].app_instance_id, SECOND_APP);
    CHECK(windows[0].minimized);
    CHECK_EQ(windows[1].id, first.id);
    CHECK_FALSE(windows[1].minimized);

    WindowInfo only[2] {};
    CHECK_EQ(window_manager_get_windows(only, 1), 2);
    CHECK_EQ(only[0].id, second.id);
    CHECK_EQ(only[1].id, 0);
    CHECK_EQ(window_manager_minimize(0), ERROR_NOT_FOUND);
    CHECK_EQ(window_manager_show(0), ERROR_NOT_FOUND);
}

namespace {

std::atomic<bool> stop_opened_apps { false };

int32_t opened_app_main(int, char*[]) {
    const TestWindow window(app_scheduler_current_app_id());
    while (!stop_opened_apps) {
        delay_millis(1);
    }
    return 0;
}

bool wait_for_windows(size_t count) {
    for (int waited = 0; window_manager_get_windows(nullptr, 0) != count && waited < 5000; waited++) {
        delay_millis(1);
    }
    return window_manager_get_windows(nullptr, 0) == count;
}

bool wait_for_topmost(AppInstanceId app) {
    for (int waited = 0; get_topmost() != app && waited < 5000; waited++) {
        delay_millis(1);
    }
    return get_topmost() == app;
}

/** Opens the app twice, with its window minimized in between. @return the number of windows after that */
size_t open_twice(uint32_t flags) {
    constexpr const char* APP_ID = "test.wm.opened";
    stop_opened_apps = false;
    if (service_manager_find_instance(APP_LOADER_MEMORY_SERVICE_ID) == nullptr) {
        REQUIRE_EQ(service_manager_add(&app_internal_loader_service_manifest, /*auto_start=*/true), ERROR_NONE);
    }
    AppManifest manifest { "test.wm.opened", "Opened", APP_CATEGORY_USER, { APP_LOCATION_MEMORY, reinterpret_cast<void*>(opened_app_main) }, flags };
    REQUIRE_EQ(app_manager_add(&manifest), ERROR_NONE);
    REQUIRE_EQ(window_manager_start_app(APP_ID), ERROR_NONE);
    REQUIRE(wait_for_windows(2));
    AppInstanceId first = 0;
    REQUIRE_EQ(app_manager_find_running_instance(APP_ID, &first), ERROR_NONE);
    WindowInfo windows[2] {};
    window_manager_get_windows(windows, 2);
    REQUIRE_EQ(window_manager_minimize(windows[1].id), ERROR_NONE);
    REQUIRE_EQ(get_topmost(), FIRST_APP);

    REQUIRE_EQ(window_manager_start_app(APP_ID), ERROR_NONE);
    if (flags & APP_MANIFEST_FLAG_SINGLE_INSTANCE) {
        CHECK(wait_for_topmost(first));
    } else {
        CHECK(wait_for_windows(3));
        CHECK_NE(get_topmost(), first);
    }
    const size_t count = window_manager_get_windows(nullptr, 0);

    stop_opened_apps = true;
    for (int waited = 0; app_manager_is_running(APP_ID) && waited < 5000; waited++) {
        delay_millis(1);
    }
    CHECK_FALSE(app_manager_is_running(APP_ID));
    app_manager_remove(APP_ID);
    return count;
}

} // namespace

TEST_CASE("opening a running app shows its window when it has a single instance") {
    Fixture fixture;
    const TestWindow first(FIRST_APP);
    CHECK_EQ(open_twice(APP_MANIFEST_FLAG_SINGLE_INSTANCE), 2);
    CHECK_EQ(open_twice(0), 3);
    CHECK_EQ(window_manager_start_app("test.wm.unknown"), ERROR_NOT_FOUND);
}
