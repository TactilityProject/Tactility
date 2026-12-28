// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <lvgl/widgets/statusbar.h>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/module.h>
#include <tactility/time.h>

#include <atomic>

extern Module lvgl_module;

namespace {

int count_shown_images(lv_obj_t* parent) {
    int count = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(parent); i++) {
        lv_obj_t* child = lv_obj_get_child(parent, static_cast<int32_t>(i));
        if (lv_obj_is_hidden(child)) {
            continue;
        }
        count += lv_obj_check_type(child, &lv_image_class) ? 1 : count_shown_images(child);
    }
    return count;
}

int count_shown_icons(lv_obj_t* statusbar) {
    lvgl_lock();
    const int count = count_shown_images(statusbar);
    lvgl_unlock();
    return count;
}

bool wait_for_shown_icons(lv_obj_t* statusbar, int expected) {
    for (int waited = 0; count_shown_icons(statusbar) != expected; waited++) {
        if (waited == 200) {
            return false;
        }
        delay_millis(10);
    }
    return true;
}

struct Fixture {
    lv_obj_t* statusbar = nullptr;

    Fixture() {
        lvgl_module_configure({
            .on_start = [] {
                lvgl_lock();
                lv_display_create(320, 240);
                lvgl_unlock();
            },
            .on_stop = nullptr,
            .task_priority = 1,
            .task_stack_size = 8192,
        });
        REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
        lvgl_lock();
        statusbar = lvgl_statusbar_create(lv_screen_active());
        lvgl_unlock();
    }

    ~Fixture() {
        CHECK_EQ(lvgl_module.stop(), ERROR_NONE);
    }
};

} // namespace

TEST_CASE("the statusbar shows changes of its icons") {
    Fixture fixture;
    CHECK_EQ(count_shown_icons(fixture.statusbar), 0);
    const int8_t id = lvgl_statusbar_icon_add("A", true);
    CHECK(wait_for_shown_icons(fixture.statusbar, 1));
    lvgl_statusbar_icon_set_visibility(id, false);
    CHECK(wait_for_shown_icons(fixture.statusbar, 0));
    lvgl_statusbar_icon_set_visibility(id, true);
    CHECK(wait_for_shown_icons(fixture.statusbar, 1));
    lvgl_statusbar_icon_remove(id);
    CHECK(wait_for_shown_icons(fixture.statusbar, 0));
}

TEST_CASE("an icon that changes while LVGL is busy doesn't wait, and is shown later") {
    Fixture fixture;
    const int8_t id = lvgl_statusbar_icon_add("A", false);
    static std::atomic<uint32_t> duration;
    duration = UINT32_MAX;
    static int8_t changed_id;
    changed_id = id;

    lvgl_lock();
    Thread* thread = thread_alloc_full("statusbar_test", 4096, [](void*) -> int32_t {
        const auto start = get_millis();
        lvgl_statusbar_icon_set_visibility(changed_id, true);
        duration = static_cast<uint32_t>(get_millis() - start);
        return 0;
    }, nullptr, -1);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    // Longer than a widget update would wait for the lock
    delay_millis(700);
    lvgl_unlock();
    CHECK_EQ(thread_join(thread, portMAX_DELAY, 1), ERROR_NONE);
    thread_free(thread);

    CHECK_LT(duration, 200);
    CHECK(wait_for_shown_icons(fixture.statusbar, 1));
    lvgl_statusbar_icon_remove(id);
}

TEST_CASE("a new statusbar shows changes after the previous one was deleted") {
    Fixture fixture;
    lvgl_lock();
    lv_obj_delete(fixture.statusbar);
    lvgl_unlock();
    const int8_t id = lvgl_statusbar_icon_add("A", true);
    lvgl_lock();
    fixture.statusbar = lvgl_statusbar_create(lv_screen_active());
    lvgl_unlock();
    CHECK_EQ(count_shown_icons(fixture.statusbar), 1);
    lvgl_statusbar_icon_set_visibility(id, false);
    CHECK(wait_for_shown_icons(fixture.statusbar, 0));
    lvgl_statusbar_icon_remove(id);
}
