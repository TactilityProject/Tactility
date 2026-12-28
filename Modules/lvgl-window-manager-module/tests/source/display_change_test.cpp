// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <lvgl/devices/device_context.h>
#include <lvgl/listener.h>
#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <lvgl/theme.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/driver.h>
#include <tactility/drivers/display.h>
#include <tactility/event.h>
#include <tactility/module.h>

#include <atomic>
#include <cstring>

extern Module lvgl_module;

namespace {

constexpr AppInstanceId APP = 0x7FFF0002;

error_t stop_result = ERROR_NONE;
std::atomic<int> draws_while_stopped { 0 };
std::atomic<int> draws { 0 };
std::atomic<bool> is_second_mono { false };
/** The display that on_start of the configuration starts, nullable */
Device* started_by_callback = nullptr;

error_t start_device(Device*) { return ERROR_NONE; }
error_t stop_device(Device*) { return stop_result; }

error_t draw_bitmap(Device* device, int32_t, int32_t, int32_t, int32_t, const void*) {
    draws++;
    draws_while_stopped += device_is_ready(device) ? 0 : 1;
    return ERROR_NONE;
}

const DisplayApi display_api = {
    .capabilities = 0,
    .reset = nullptr,
    .init = nullptr,
    .draw_bitmap = draw_bitmap,
    .clear = nullptr,
    .refresh = nullptr,
    .mirror = nullptr,
    .swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .get_mirror_x = nullptr,
    .get_mirror_y = nullptr,
    .set_gap = nullptr,
    .get_gap_x = nullptr,
    .get_gap_y = nullptr,
    .invert_color = nullptr,
    .disp_on_off = nullptr,
    .disp_sleep = nullptr,
    .get_color_format = [](Device* device) {
        const bool is_mono = is_second_mono && strcmp(device->name, "display_change_test1") == 0;
        return is_mono ? DISPLAY_COLOR_FORMAT_MONOCHROME : DISPLAY_COLOR_FORMAT_RGB565;
    },
    .get_resolution_x = [](Device*) -> uint16_t { return 320; },
    .get_resolution_y = [](Device*) -> uint16_t { return 240; },
    .get_frame_buffer = nullptr,
    .get_frame_buffer_count = nullptr,
    .get_backlight = nullptr,
    .has_capability = nullptr,
    .get_shape = nullptr,
};

Driver display_driver = {
    .name = "display_change_test",
    .compatible = (const char*[]) { "display_change_test,display", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .api = &display_api,
    .device_type = &DISPLAY_TYPE,
    .internal = nullptr,
};

/** @return the device of the default display, or nullptr when there is no display */
const Device* get_default_device() {
    lvgl_lock();
    lv_display_t* display = lv_display_get_default();
    const Device* device = display != nullptr ? static_cast<LvglDeviceContext*>(lv_display_get_driver_data(display))->device : nullptr;
    lvgl_unlock();
    return device;
}

int count_displays() {
    int count = 0;
    lvgl_lock();
    for (lv_display_t* display = lv_display_get_next(nullptr); display != nullptr; display = lv_display_get_next(display)) {
        count++;
    }
    lvgl_unlock();
    return count;
}

struct Fixture {
    Device first { .name = "display_change_test0" };
    Device second { .name = "display_change_test1" };
    TaskEventGroup group {};
    WindowId window = 0;

    Fixture() {
        stop_result = ERROR_NONE;
        draws_while_stopped = 0;
        is_second_mono = false;
        started_by_callback = nullptr;
        REQUIRE_EQ(driver_construct_add(&display_driver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&first, "display_change_test,display"), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&second, "display_change_test,display"), ERROR_NONE);
        lvgl_module_configure({
            .on_start = [] {
                if (started_by_callback != nullptr) {
                    CHECK_EQ(device_start(started_by_callback), ERROR_NONE);
                }
                lvgl_lock();
                const bool has_display = lv_display_get_default() != nullptr;
                lvgl_unlock();
                if (has_display) {
                    CHECK_EQ(window_manager_start(), ERROR_NONE);
                }
            },
            .on_stop = [] { window_manager_stop(); },
            .task_priority = 1,
            .task_stack_size = 8192,
        });
        task_event_group_construct(&group);
    }

    ~Fixture() {
        window_manager_close(window);
        CHECK_EQ(lvgl_module.stop(), ERROR_NONE);
        CHECK_EQ(device_stop_remove_destruct(&first), ERROR_NONE);
        CHECK_EQ(device_stop_remove_destruct(&second), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&display_driver), ERROR_NONE);
        task_event_group_destruct(&group);
        CHECK_EQ(draws_while_stopped, 0);
    }

    void open_window() {
        REQUIRE_EQ(window_manager_open(APP, &group, &window, nullptr), ERROR_NONE);
    }

    /** @return true when the app has to build its window */
    bool build_window() const {
        WindowContent content {};
        if (!window_manager_begin(window, &content)) {
            return false;
        }
        if (content.is_new) {
            lv_label_create(content.root);
        }
        window_manager_end(window);
        return content.is_new;
    }
};

} // namespace

TEST_CASE("the UI starts when the first display starts after LVGL") {
    Fixture fixture;
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    CHECK_EQ(count_displays(), 0);
    CHECK_EQ(window_manager_open(APP, nullptr, &fixture.window, nullptr), ERROR_INVALID_STATE);

    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    CHECK_EQ(get_default_device(), &fixture.first);
    fixture.open_window();
    CHECK(fixture.build_window());
}

TEST_CASE("the window of an app is built again after its display stopped and started") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    fixture.open_window();
    CHECK(fixture.build_window());

    REQUIRE_EQ(device_stop(&fixture.first), ERROR_NONE);
    CHECK_EQ(count_displays(), 0);
    CHECK_FALSE(fixture.build_window());

    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    CHECK_EQ(count_displays(), 1);
    CHECK(fixture.build_window());
}

TEST_CASE("the UI returns to a display that fails to stop") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    fixture.open_window();
    CHECK(fixture.build_window());

    stop_result = ERROR_RESOURCE;
    CHECK_EQ(device_stop(&fixture.first), ERROR_RESOURCE);
    stop_result = ERROR_NONE;
    CHECK_EQ(get_default_device(), &fixture.first);
    CHECK(fixture.build_window());
}

TEST_CASE("a second display starts and stops without a restart of the UI") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    fixture.open_window();
    CHECK(fixture.build_window());
    SUBCASE("with the same theme") {}
    // The widgets of the first display keep using the styles of its theme
    SUBCASE("with another theme") { is_second_mono = true; }
    const lv_theme_t* theme = lv_display_get_theme(lv_display_get_default());

    REQUIRE_EQ(device_start(&fixture.second), ERROR_NONE);
    CHECK_EQ(lv_display_get_theme(lv_display_get_default()), theme);
    CHECK_FALSE(lvgl_theme_is_mono());
    CHECK_EQ(count_displays(), 2);
    CHECK_EQ(get_default_device(), &fixture.first);
    REQUIRE_EQ(device_stop(&fixture.second), ERROR_NONE);
    CHECK_EQ(count_displays(), 1);

    WindowContent content {};
    REQUIRE(window_manager_begin(fixture.window, &content));
    CHECK_FALSE(content.is_new);
    window_manager_end(fixture.window);
}

TEST_CASE("the UI moves to the other display when the default display stops") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    REQUIRE_EQ(device_start(&fixture.second), ERROR_NONE);
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    const Device* device = get_default_device();
    Device& stopped = device == &fixture.first ? fixture.first : fixture.second;
    const Device& other = device == &fixture.first ? fixture.second : fixture.first;
    int events = 0;
    LvglListener listener {
        .on_started = [](void* context) { *static_cast<int*>(context) += 1; },
        .on_stopping = [](void* context) { *static_cast<int*>(context) += 10; },
        .context = &events,
    };
    REQUIRE_EQ(lvgl_listener_add(&listener), ERROR_NONE);
    fixture.open_window();
    CHECK(fixture.build_window());

    REQUIRE_EQ(device_stop(&stopped), ERROR_NONE);
    CHECK_EQ(get_default_device(), &other);
    CHECK_EQ(events, 12);
    CHECK(fixture.build_window());
    CHECK_EQ(lvgl_listener_remove(&listener), ERROR_NONE);
}

TEST_CASE("a start event that arrives after the display stopped is ignored") {
    Fixture fixture;
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
    const DeviceEventInfo event { &fixture.second, DEVICE_EVENT_STARTED };
    event_emit(device_event_channel(), &fixture.second, &event, sizeof(event));
    CHECK_EQ(count_displays(), 1);
}

TEST_CASE("on_start can start a display") {
    Fixture fixture;
    SUBCASE("the first one") {
        started_by_callback = &fixture.first;
        REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
        CHECK_EQ(count_displays(), 1);
    }
    SUBCASE("a second one") {
        started_by_callback = &fixture.second;
        REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
        REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
        CHECK_EQ(count_displays(), 2);
    }
    SUBCASE("a second one while the first one starts") {
        REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
        started_by_callback = &fixture.second;
        REQUIRE_EQ(device_start(&fixture.first), ERROR_NONE);
        CHECK_EQ(count_displays(), 2);
    }
    CHECK_EQ(get_default_device(), &fixture.first);
    fixture.open_window();
    CHECK(fixture.build_window());
}
