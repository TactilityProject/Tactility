// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <lvgl/devices/keyboard.h>
#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <lvgl/widgets/statusbar.h>
#include <lvgl/widgets/toolbar.h>
#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/delay.h>
#include <tactility/event.h>
#include <tactility/module.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <iterator>
#include <numeric>

extern Module lvgl_module;

namespace {

constexpr AppInstanceId FIRST_APP = 0x7FFF0001;
constexpr AppInstanceId SECOND_APP = 0x7FFF0002;
constexpr int32_t WIDTH = 800;
constexpr int32_t HEIGHT = 480;

std::atomic<bool> display_ready { false };

/** What the simulated pointer does. Guarded by the LVGL lock. */
struct {
    lv_point_t point {};
    bool pressed = false;
} pointer;

void read_pointer(lv_indev_t*, lv_indev_data_t* data) {
    data->point = pointer.point;
    data->state = pointer.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

struct Fixture {
    explicit Fixture(WindowMode mode = WINDOW_MODE_STACKED) {
        display_ready = false;
        pointer = {};
        lvgl_module_configure({
            .on_start = [] {
                lv_display_t* display = lv_display_create(WIDTH, HEIGHT);
                lv_indev_t* indev = lv_indev_create();
                lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
                lv_indev_set_read_cb(indev, read_pointer);
                lv_indev_set_display(indev, display);
                display_ready = display != nullptr;
            },
            .on_stop = nullptr,
            .task_priority = 1,
            .task_stack_size = 16384,
        });
        REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
        for (int waited = 0; !display_ready && waited < 5000; waited++) {
            delay_millis(1);
        }
        const SystemBarsConfig config {};
        system_bars_configure(&config);
        REQUIRE_EQ(window_manager_set_mode(mode), ERROR_NONE);
        REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    }

    ~Fixture() {
        window_manager_stop();
        window_manager_set_mode(WINDOW_MODE_SINGLE);
        window_manager_configure(nullptr);
        delay_millis(20);
        lvgl_module.stop();
    }
};

struct TestWindow {
    AppInstanceId app;
    TaskEventGroup group {};
    WindowId id = 0;
    EventSubscription* events = nullptr;
    // Valid while the window is live
    lv_obj_t* root = nullptr;
    lv_obj_t* toolbar = nullptr;
    lv_obj_t* textarea = nullptr;

    explicit TestWindow(AppInstanceId app, bool with_toolbar = true) : app(app) {
        task_event_group_construct(&group);
        REQUIRE_EQ(window_manager_open(app, &group, &id, &events), ERROR_NONE);
        build(with_toolbar);
    }

    ~TestWindow() {
        window_manager_close(id);
        task_event_group_destruct(&group);
    }

    bool build(bool with_toolbar = true) {
        WindowContent content {};
        if (!window_manager_begin(id, &content)) {
            return false;
        }
        if (content.is_new) {
            root = content.root;
            toolbar = with_toolbar ? window_manager_toolbar_create(root, app, "Title") : nullptr;
            textarea = lv_textarea_create(root);
            lv_obj_set_pos(textarea, 0, 100);
            lv_obj_set_size(textarea, 100, 60);
        }
        window_manager_end(id);
        return content.is_new;
    }
};

AppInstanceId get_topmost() {
    AppInstanceId topmost = 0;
    window_manager_get_topmost_app(&topmost);
    return topmost;
}

void point(int32_t x, int32_t y, bool pressed) {
    lvgl_lock();
    pointer = { { x, y }, pressed };
    lvgl_unlock();
    // Longer than the period in which LVGL reads input devices
    delay_millis(100);
}

lv_area_t get_area(const lv_obj_t* obj) {
    lvgl_lock();
    lv_obj_update_layout(obj);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    lvgl_unlock();
    return area;
}

int32_t get_width(const lv_obj_t* obj) {
    const lv_area_t area = get_area(obj);
    return lv_area_get_width(&area);
}

/** Clicks the last of the window buttons, which come after the close button and the title */
void press_maximize(lv_obj_t* toolbar) {
    lvgl_lock();
    lv_obj_send_event(lv_obj_get_child(toolbar, 2), LV_EVENT_SHORT_CLICKED, nullptr);
    lvgl_unlock();
}

void count_event(lv_event_t* event) {
    (*static_cast<int*>(lv_event_get_user_data(event)))++;
}

lv_group_t* get_active_group() {
    lvgl_lock();
    lv_group_t* group = lvgl_keyboard_get_app_group();
    lvgl_unlock();
    return group;
}

} // namespace

TEST_CASE("stacked windows are live together, and only the focused one gets keys") {
    Fixture fixture;
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    CHECK_EQ(window_manager_get_state(first.id), WINDOW_STATE_GRANTED);
    CHECK_EQ(window_manager_get_state(second.id), WINDOW_STATE_GRANTED);
    CHECK_EQ(get_topmost(), SECOND_APP);
    CHECK_NE(lv_obj_get_group(first.textarea), lv_obj_get_group(second.textarea));
    CHECK_EQ(get_active_group(), lv_obj_get_group(second.textarea));
    CHECK_LT(get_width(second.root), WIDTH);

    // Nothing is built again when the order changes
    REQUIRE_EQ(window_manager_show(first.id), ERROR_NONE);
    CHECK_EQ(get_topmost(), FIRST_APP);
    CHECK_EQ(get_active_group(), lv_obj_get_group(first.textarea));
    CHECK_FALSE(first.build());
    CHECK_FALSE(second.build());

    REQUIRE_EQ(window_manager_minimize(first.id), ERROR_NONE);
    CHECK_EQ(window_manager_get_state(first.id), WINDOW_STATE_REVOKED);
    CHECK_EQ(get_active_group(), lv_obj_get_group(second.textarea));
    REQUIRE_EQ(window_manager_show(first.id), ERROR_NONE);
    CHECK(first.build());
    CHECK_EQ(get_topmost(), FIRST_APP);
}

TEST_CASE("pressing a stacked window raises it, and its toolbar moves it") {
    Fixture fixture;
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    // The windows cascade, so one of them has its top left corner in view
    TestWindow& lower = first;
    const lv_area_t before = get_area(lower.root);
    REQUIRE_LT(before.x1, get_area(second.root).x1);

    point(before.x1 + 5, before.y1 + 120, true);
    point(before.x1 + 5, before.y1 + 120, false);
    CHECK_EQ(get_topmost(), FIRST_APP);
    CHECK_EQ(get_active_group(), lv_obj_get_group(first.textarea));

    const lv_area_t toolbar = get_area(lower.toolbar);
    const int32_t x = (toolbar.x1 + toolbar.x2) / 2;
    const int32_t y = (toolbar.y1 + toolbar.y2) / 2;
    point(x, y, true);
    point(x + 60, y + 40, true);
    const lv_area_t moved = get_area(lower.root);
    CHECK_EQ(moved.x1, before.x1 + 60);
    CHECK_EQ(moved.y1, before.y1 + 40);

    // It can't be moved out of reach
    point(WIDTH - 1, HEIGHT - 1, true);
    point(WIDTH - 1, HEIGHT - 1, false);
    const lv_area_t cornered = get_area(lower.root);
    CHECK_LT(cornered.x1, WIDTH - 20);
    CHECK_LT(cornered.y1, HEIGHT - 20);

    // It is still there after it was minimized
    REQUIRE_EQ(window_manager_minimize(first.id), ERROR_NONE);
    REQUIRE_EQ(window_manager_show(first.id), ERROR_NONE);
    REQUIRE(first.build());
    CHECK_EQ(get_area(first.root).x1, cornered.x1);
}

TEST_CASE("a stacked window moves by the buttons in its toolbar, without clicking them") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    static int clicks;
    clicks = 0;
    lvgl_lock();
    lv_obj_t* button = lvgl_toolbar_add_text_button_action(window.toolbar, "X", [](lv_event_t*) { clicks++; }, nullptr);
    lvgl_unlock();
    const lv_area_t area = get_area(button);
    const lv_area_t before = get_area(window.root);
    const int32_t x = (area.x1 + area.x2) / 2;
    const int32_t y = (area.y1 + area.y2) / 2;
    point(x, y, true);
    point(x + 30, y + 40, true);
    point(x + 30, y + 40, false);
    CHECK_EQ(get_area(window.root).x1, before.x1 + 30);
    CHECK_EQ(clicks, 0);

    point(x + 30, y + 40, true);
    point(x + 30, y + 40, false);
    CHECK_EQ(clicks, 1);
}

TEST_CASE("moving a stacked window redraws everything that changed") {
    Fixture fixture;
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    static uint16_t pixels[WIDTH * HEIGHT];
    static uint16_t expected[WIDTH * HEIGHT];

    lvgl_lock();
    lv_display_t* display = lv_display_get_default();
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, pixels, nullptr, sizeof(pixels), LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(display, [](lv_display_t* flushed, const lv_area_t*, uint8_t*) { lv_display_flush_ready(flushed); });
    // Windows that look the same hide mistakes
    lv_obj_set_style_bg_color(first.root, lv_color_hex(0xFF0000), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(second.root, lv_color_hex(0x00FF00), LV_STATE_DEFAULT);
    // The test display has no theme
    for (lv_obj_t* root : { first.root, second.root }) {
        lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_STATE_DEFAULT);
    }
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(display);
    // Both windows are visible
    CHECK_GT(std::ranges::count(pixels, 0xF800), 0);
    CHECK_GT(std::ranges::count(pixels, 0x07E0), 0);
    lvgl_unlock();

    const lv_area_t toolbar = get_area(second.toolbar);
    const lv_point_t start = { (toolbar.x1 + toolbar.x2) / 2, (toolbar.y1 + toolbar.y2) / 2 };
    point(start.x, start.y, true);
    // Every direction, a move without overlap, and moves that are stopped at the edges
    constexpr lv_point_t OFFSETS[] = { { 40, 30 }, { 80, 10 }, { 30, 40 }, { 0, 0 }, { 0, 50 }, { 60, 50 }, { -200, 0 }, { 380, 300 }, { -300, -100 }, { 10, 10 } };
    for (const auto& offset : OFFSETS) {
        point(start.x + offset.x, start.y + offset.y, true);
        lvgl_lock();
        lv_refr_now(display);
        std::copy(std::begin(pixels), std::end(pixels), std::begin(expected));
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(display);
        const auto different = std::inner_product(std::begin(pixels), std::end(pixels), std::begin(expected), 0, std::plus<>(), std::not_equal_to<>());
        lvgl_unlock();
        CAPTURE(offset.x);
        CAPTURE(offset.y);
        CHECK_EQ(different, 0);
    }
    point(start.x, start.y, false);
}

TEST_CASE("windows without a toolbar get a title bar and start maximized") {
    Fixture fixture;
    TestWindow window(FIRST_APP, false);
    lvgl_lock();
    lv_obj_t* frame = lv_obj_get_parent(window.root);
    lv_obj_t* title_bar = lv_obj_get_child(frame, 0);
    REQUIRE_NE(title_bar, window.root);
    // The app gets the keys
    CHECK_EQ(lv_obj_get_group(title_bar), nullptr);
    lvgl_unlock();
    CHECK_EQ(get_width(window.root), WIDTH);
    CHECK_GT(get_area(window.root).y1, get_area(title_bar).y2);
    const int32_t bar_y = get_area(title_bar).y1;

    press_maximize(title_bar);
    CHECK_LT(get_width(window.root), WIDTH);
    CHECK_LT(get_area(window.root).y2, HEIGHT - 1);

    const lv_area_t before = get_area(frame);
    const lv_area_t bar = get_area(title_bar);
    point((bar.x1 + bar.x2) / 2, (bar.y1 + bar.y2) / 2, true);
    point((bar.x1 + bar.x2) / 2 + 50, (bar.y1 + bar.y2) / 2 + 30, true);
    point((bar.x1 + bar.x2) / 2 + 50, (bar.y1 + bar.y2) / 2 + 30, false);
    CHECK_EQ(get_area(frame).x1, before.x1 + 50);

    // Single mode has no title bars
    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_SINGLE), ERROR_NONE);
    REQUIRE(window.build(false));
    CHECK_EQ(get_area(window.root).y1, bar_y);
}

TEST_CASE("a header of an app replaces the title bar") {
    Fixture fixture;
    TaskEventGroup group {};
    task_event_group_construct(&group);
    WindowId id = 0;
    REQUIRE_EQ(window_manager_open(FIRST_APP, &group, &id, nullptr), ERROR_NONE);
    WindowContent content {};
    REQUIRE(window_manager_begin(id, &content));
    lv_obj_t* header = lv_obj_create(content.root);
    lv_obj_set_size(header, LV_PCT(100), 60);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_t* close = lv_button_create(header);
    lv_label_create(close);
    lv_obj_t* other = lv_button_create(header);
    window_manager_set_header(header, close);
    lv_obj_t* frame = lv_obj_get_parent(content.root);
    CHECK_EQ(lv_obj_get_child_count(frame), 1);
    CHECK_EQ(lv_obj_get_index(close), 0);
    CHECK_GT(lv_obj_get_index(other), 1);
    window_manager_end(id);

    const lv_area_t before = get_area(frame);
    CHECK_LT(lv_area_get_width(&before), WIDTH);
    const lv_area_t area = get_area(header);
    point(area.x2 - 20, area.y1 + 30, true);
    point(area.x2 + 20, area.y1 + 50, true);
    point(area.x2 + 20, area.y1 + 50, false);
    CHECK_EQ(get_area(frame).x1, before.x1 + 40);
    window_manager_close(id);
    task_event_group_destruct(&group);
}

TEST_CASE("a window can be maximized and restored") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    const lv_area_t before = get_area(window.root);
    press_maximize(window.toolbar);
    CHECK_EQ(get_width(window.root), WIDTH);
    CHECK_FALSE(window.build());

    // A maximized window doesn't move
    const lv_area_t toolbar = get_area(window.toolbar);
    point((toolbar.x1 + toolbar.x2) / 2, toolbar.y1 + 10, true);
    point((toolbar.x1 + toolbar.x2) / 2 + 50, toolbar.y1 + 50, true);
    point((toolbar.x1 + toolbar.x2) / 2 + 50, toolbar.y1 + 50, false);
    CHECK_EQ(get_area(window.root).x1, 0);

    // It is still maximized after it was minimized
    REQUIRE_EQ(window_manager_minimize(window.id), ERROR_INVALID_STATE);
    TestWindow other(SECOND_APP);
    REQUIRE_EQ(window_manager_minimize(window.id), ERROR_NONE);
    REQUIRE_EQ(window_manager_show(window.id), ERROR_NONE);
    REQUIRE(window.build());
    CHECK_EQ(get_width(window.root), WIDTH);

    press_maximize(window.toolbar);
    const lv_area_t after = get_area(window.root);
    CHECK_EQ(after.x1, before.x1);
    CHECK_EQ(after.y1, before.y1);
    CHECK_EQ(after.x2, before.x2);
    CHECK_EQ(after.y2, before.y2);
}

TEST_CASE("the maximize button is between the close button and the title, and stays when the actions are cleared") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    lvgl_lock();
    CHECK_EQ(lv_obj_get_child_count(window.toolbar), 6);
    lvgl_toolbar_add_text_button_action(window.toolbar, "A", [](lv_event_t*) {}, nullptr);
    lvgl_toolbar_clear_actions(window.toolbar);
    CHECK_EQ(lv_obj_get_child_count(window.toolbar), 6);
    lv_obj_update_layout(window.toolbar);
    const lv_obj_t* button = lv_obj_get_child(window.toolbar, 2);
    CHECK_GE(lv_obj_get_x(button), lv_obj_get_x2(lv_obj_get_child(window.toolbar, 0)));
    CHECK_LE(lv_obj_get_x2(button), lv_obj_get_x(lv_obj_get_child(window.toolbar, 1)));
    lvgl_unlock();

    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_SINGLE), ERROR_NONE);
    REQUIRE(window.build());
    lvgl_lock();
    CHECK_EQ(lv_obj_get_child_count(window.toolbar), 2);
    lvgl_unlock();
}

/** @return the frame of a window that was moved away from the edges of the display */
static lv_obj_t* move_from_edges(const TestWindow& window) {
    const lv_area_t toolbar = get_area(window.toolbar);
    const lv_point_t start = { (toolbar.x1 + toolbar.x2) / 2, (toolbar.y1 + toolbar.y2) / 2 };
    point(start.x, start.y, true);
    point(start.x + 40 - toolbar.x1, start.y + 60 - toolbar.y1, true);
    point(start.x + 40 - toolbar.x1, start.y + 60 - toolbar.y1, false);
    lvgl_lock();
    lv_obj_t* frame = lv_obj_get_parent(window.root);
    lvgl_unlock();
    return frame;
}

TEST_CASE("dragging the edges of a window resizes it") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    lv_obj_t* frame = move_from_edges(window);
    lvgl_lock();
    const uint32_t widget_count = lv_obj_get_child_count(lv_obj_get_parent(frame));
    lvgl_unlock();
    const lv_area_t before = get_area(frame);

    // The bottom right corner, just outside of the window. The size changes when it's released.
    point(before.x2 + 4, before.y2 + 4, true);
    point(before.x2 + 54, before.y2 + 34, true);
    CHECK_EQ(get_area(frame).x2, before.x2);
    point(before.x2 + 54, before.y2 + 34, false);
    lv_area_t after = get_area(frame);
    CHECK_EQ(after.x1, before.x1);
    CHECK_EQ(after.y1, before.y1);
    CHECK_EQ(after.x2, before.x2 + 50);
    CHECK_EQ(after.y2, before.y2 + 30);
    lvgl_lock();
    CHECK_EQ(lv_obj_get_child_count(lv_obj_get_parent(frame)), widget_count);
    lvgl_unlock();

    // The left edge only changes the width
    const int32_t middle = (after.y1 + after.y2) / 2;
    point(after.x1 - 4, middle, true);
    point(after.x1 + 36, middle + 20, true);
    point(after.x1 + 36, middle + 20, false);
    const lv_area_t narrower = get_area(frame);
    CHECK_EQ(narrower.x1, after.x1 + 40);
    CHECK_EQ(narrower.x2, after.x2);
    CHECK_EQ(narrower.y2, after.y2);

    // It keeps a size at which it can be used, and stays in the area
    point(narrower.x2 + 4, middle, true);
    point(0, middle, true);
    point(0, middle, false);
    CHECK_GT(get_width(frame), 100);
    after = get_area(frame);
    point(after.x2 + 4, middle, true);
    point(WIDTH - 1, middle, true);
    point(WIDTH - 1, middle, false);
    CHECK_LT(get_area(frame).x2, WIDTH);

    // A press without a drag changes nothing
    after = get_area(frame);
    point(after.x1 - 4, middle, true);
    point(after.x1 - 4, middle, false);
    CHECK_EQ(get_area(frame).x1, after.x1);
}

/** @return the page bar: root > container (after the background) > page bar, below the statusbar and the windows. Call with the LVGL lock held. */
static lv_obj_t* get_page_bar() {
    return lv_obj_get_child(lv_obj_get_child(lv_obj_get_child(lv_screen_active(), 0), 1), -1);
}

TEST_CASE("the toolbar of every stacked window has its own page buttons, before the actions") {
    Fixture fixture;
    static int first_presses;
    static int second_presses;
    first_presses = 0;
    second_presses = 0;
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    lvgl_lock();
    lvgl_toolbar_add_text_button_action(first.toolbar, "A", [](lv_event_t*) {}, nullptr);
    // The close button, the title, the maximize button, the main action, the page buttons and the action
    REQUIRE_EQ(lv_obj_get_child_count(first.toolbar), 7);
    lv_obj_t* main = lv_obj_get_child(first.toolbar, 3);
    lv_obj_t* previous = lv_obj_get_child(first.toolbar, 4);
    CHECK(lv_obj_is_hidden(main));
    CHECK(lv_obj_is_hidden(previous));
    // The first window isn't the topmost one
    system_bars_set_widget_page_buttons(first.textarea, [](void*) { first_presses++; }, [](void*) {}, true);
    system_bars_set_widget_page_buttons(second.textarea, [](void*) { second_presses++; }, [](void*) {}, true);
    CHECK(lv_obj_is_hidden(main));
    CHECK_FALSE(lv_obj_is_hidden(previous));
    CHECK(lv_obj_is_hidden(get_page_bar()));
    lv_obj_update_layout(first.toolbar);
    CHECK_LE(lv_obj_get_x2(lv_obj_get_child(first.toolbar, 5)), lv_obj_get_x(lv_obj_get_child(first.toolbar, 6)));
    lv_obj_send_event(previous, LV_EVENT_SHORT_CLICKED, nullptr);
    CHECK_EQ(first_presses, 1);
    CHECK_EQ(second_presses, 0);
    lvgl_toolbar_clear_actions(first.toolbar);
    CHECK_EQ(lv_obj_get_child_count(first.toolbar), 6);
    lvgl_unlock();
}

TEST_CASE("the page bar has the page buttons when the header with them is deleted, and in single mode") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    lvgl_lock();
    system_bars_set_widget_page_buttons(window.textarea, [](void*) {}, [](void*) {}, true);
    CHECK(lv_obj_is_hidden(get_page_bar()));
    lv_obj_delete(window.toolbar);
    CHECK_FALSE(lv_obj_is_hidden(get_page_bar()));
    lvgl_unlock();

    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_SINGLE), ERROR_NONE);
    REQUIRE(window.build());
    lvgl_lock();
    system_bars_set_widget_page_buttons(window.textarea, [](void*) {}, [](void*) {}, true);
    CHECK_FALSE(lv_obj_is_hidden(get_page_bar()));
    lvgl_unlock();
}

TEST_CASE("a title bar and a header of the app have the main action") {
    Fixture fixture;
    static int presses;
    presses = 0;
    TestWindow window(FIRST_APP, false);
    lvgl_lock();
    system_bars_set_main_action("A", [](void*) { presses++; }, nullptr);
    lv_obj_t* title_bar = lv_obj_get_child(lv_obj_get_parent(window.root), 0);
    lv_obj_t* main = lv_obj_get_child(title_bar, 3);
    CHECK_FALSE(lv_obj_is_hidden(main));
    lv_obj_send_event(main, LV_EVENT_SHORT_CLICKED, nullptr);
    CHECK_EQ(presses, 1);

    lv_obj_t* header = lv_obj_create(window.root);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_t* close = lv_button_create(header);
    window_manager_set_header(header, close);
    // The close button, the maximize button, the main action and the page buttons
    REQUIRE_EQ(lv_obj_get_child_count(header), 5);
    main = lv_obj_get_child(header, 2);
    CHECK_FALSE(lv_obj_is_hidden(main));
    CHECK(lv_obj_is_hidden(lv_obj_get_child(header, 3)));
    lv_obj_send_event(main, LV_EVENT_SHORT_CLICKED, nullptr);
    CHECK_EQ(presses, 2);
    lvgl_unlock();
}

TEST_CASE("the main button of the system bars opens the start menu in stacked mode, and the layout has a taskbar") {
    Fixture fixture(WINDOW_MODE_SINGLE);
    static int menus;
    static int actions;
    menus = 0;
    actions = 0;
    REQUIRE_EQ(window_manager_stop(), ERROR_NONE);
    const SystemBarsConfig config { .show_start_menu = [] { menus++; } };
    system_bars_configure(&config);
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    TestWindow window(FIRST_APP);
    lvgl_lock();
    system_bars_set_main_action("A", [](void*) { actions++; }, nullptr);
    CHECK_EQ(system_bars_get_layout(), SYSTEM_BARS_LAYOUT_SPLIT);
    CHECK_EQ(lv_obj_get_index(system_bars_get_statusbar()), 0);
    lv_obj_t* page_bar = get_page_bar();
    lv_obj_t* main = lv_obj_get_child(page_bar, 0);
    lv_obj_send_event(main, LV_EVENT_SHORT_CLICKED, nullptr);
    CHECK_EQ(actions, 1);
    CHECK_EQ(menus, 0);
    lvgl_unlock();

    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_STACKED), ERROR_NONE);
    REQUIRE(window.build());
    lvgl_lock();
    lv_obj_t* statusbar = system_bars_get_statusbar();
    CHECK_EQ(system_bars_get_layout(), SYSTEM_BARS_LAYOUT_BOTTOM);
    CHECK_EQ(lv_obj_get_index(statusbar), 1);
    CHECK_EQ(lv_obj_get_parent(lv_obj_get_parent(page_bar)), statusbar);
    CHECK_FALSE(lv_obj_is_hidden(main));
    lv_obj_send_event(main, LV_EVENT_SHORT_CLICKED, nullptr);
    CHECK_EQ(actions, 1);
    CHECK_EQ(menus, 1);
    lvgl_unlock();
    CHECK_EQ(get_area(statusbar).y2, HEIGHT - 1);
    CHECK_LT(get_area(window.root).y2, get_area(statusbar).y1);

    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_SINGLE), ERROR_NONE);
    CHECK_EQ(system_bars_get_layout(), SYSTEM_BARS_LAYOUT_SPLIT);
    CHECK_EQ(get_area(statusbar).y1, 0);
    lvgl_lock();
    CHECK_EQ(get_page_bar(), page_bar);
    lvgl_unlock();
}

TEST_CASE("the background is behind the windows and the semi-transparent taskbar") {
    Fixture fixture(WINDOW_MODE_SINGLE);
    REQUIRE_EQ(window_manager_stop(), ERROR_NONE);
    const SystemBarsConfig config { .show_start_menu = [] {} };
    system_bars_configure(&config);
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_STACKED), ERROR_NONE);
    static uint16_t pixels[WIDTH * HEIGHT];
    lv_image_dsc_t image {};
    image.header.magic = LV_IMAGE_HEADER_MAGIC;
    image.header.cf = LV_COLOR_FORMAT_RGB565;
    image.header.w = WIDTH;
    image.header.h = HEIGHT;
    image.header.stride = WIDTH * 2;
    image.data_size = sizeof(pixels);
    image.data = reinterpret_cast<const uint8_t*>(pixels);

    lvgl_lock();
    lv_obj_t* statusbar = system_bars_get_statusbar();
    lv_obj_t* container = lv_obj_get_parent(statusbar);
    lv_obj_t* background = lv_obj_get_child(lv_obj_get_parent(container), 0);
    const lv_opa_t opacity = lv_obj_get_style_bg_opa(statusbar, LV_PART_MAIN);
    CHECK(lv_obj_is_hidden(background));
    system_bars_set_background(&image);
    CHECK_FALSE(lv_obj_is_hidden(background));
    CHECK_LT(lv_obj_get_index(background), lv_obj_get_index(container));
    CHECK_EQ(lv_obj_get_style_bg_opa(statusbar, LV_PART_MAIN), LV_OPA_60);
    lvgl_unlock();
    const lv_area_t area = get_area(background);
    CHECK_EQ(area.x1, 0);
    CHECK_EQ(area.y1, 0);
    CHECK_EQ(area.x2, WIDTH - 1);
    CHECK_EQ(area.y2, HEIGHT - 1);

    lvgl_lock();
    system_bars_set_background(nullptr);
    CHECK(lv_obj_is_hidden(background));
    CHECK_EQ(lv_obj_get_style_bg_opa(statusbar, LV_PART_MAIN), opacity);
    lvgl_unlock();
}

TEST_CASE("a swipe down from the top edge opens the system menu over windows, and lower on a toolbar it moves the window") {
    Fixture fixture(WINDOW_MODE_SINGLE);
    static int menus;
    static int32_t swipe_x;
    menus = 0;
    REQUIRE_EQ(window_manager_stop(), ERROR_NONE);
    const SystemBarsConfig config {
        .show_menu = [](int32_t x) { menus++; swipe_x = x; },
        .show_start_menu = [] {},
    };
    system_bars_configure(&config);
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_STACKED), ERROR_NONE);
    REQUIRE_EQ(system_bars_get_layout(), SYSTEM_BARS_LAYOUT_BOTTOM);
    TestWindow window(FIRST_APP);
    lvgl_lock();
    lv_obj_align(window.toolbar, LV_ALIGN_TOP_LEFT, 0, 0);
    lvgl_unlock();
    const auto swipe = [](int32_t x, int32_t y, int32_t distance) {
        point(x, y, true);
        point(x, y + distance / 2, true);
        point(x, y + distance, true);
        point(x, y + distance, false);
    };

    // Beside the window
    swipe(WIDTH - 5, 20, 200);
    CHECK_EQ(menus, 1);
    CHECK_EQ(swipe_x, WIDTH - 5);

    // Move the window to the top edge
    lv_area_t toolbar = get_area(window.toolbar);
    const int32_t x = (toolbar.x1 + toolbar.x2) / 2;
    const int32_t y = toolbar.y2 - 5;
    point(x, y, true);
    point(x, y - toolbar.y1 / 2, true);
    point(x, y - toolbar.y1, true);
    point(x, y - toolbar.y1, false);
    toolbar = get_area(window.toolbar);
    REQUIRE_LE(toolbar.y1, 2);
    CHECK_EQ(menus, 1);

    // From the edge of the screen, on the toolbar and on the maximize button in it
    const lv_area_t docked = get_area(window.root);
    swipe(x, 4, 200);
    CHECK_EQ(menus, 2);
    CHECK_EQ(swipe_x, x);
    lvgl_lock();
    lv_obj_t* maximize = lv_obj_get_child(window.toolbar, 2);
    lvgl_unlock();
    const lv_area_t button = get_area(maximize);
    swipe((button.x1 + button.x2) / 2, 8, 200);
    CHECK_EQ(menus, 3);
    CHECK_EQ(get_area(window.root).y1, docked.y1);
    CHECK_EQ(lv_area_get_width(&docked), lv_obj_get_width(window.root));

    // Lower on the toolbar
    swipe(x, toolbar.y2 - 5, 200);
    CHECK_EQ(menus, 3);
    CHECK_EQ(get_area(window.root).y1, docked.y1 + 200);

    // A maximized window can't be moved, so all of the zone opens the menu
    press_maximize(window.toolbar);
    swipe(x, LV_DPX(32) - 2, 200);
    CHECK_EQ(menus, 4);

    // Pointers that were removed, such as the ones of UI tests, don't keep others from working
    for (int i = 0; i < 6; i++) {
        lvgl_lock();
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, read_pointer);
        lv_indev_set_display(indev, lv_display_get_default());
        system_bars_add_pointer(indev);
        lvgl_unlock();
        const int before = menus;
        swipe(WIDTH / 2, 8, 200);
        CHECK_GT(menus, before);
        lvgl_lock();
        lv_indev_delete(indev);
        lvgl_unlock();
    }
}

TEST_CASE("changing the mode builds the windows again") {
    Fixture fixture(WINDOW_MODE_SINGLE);
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    CHECK_EQ(window_manager_get_state(first.id), WINDOW_STATE_REVOKED);
    CHECK_EQ(get_width(second.root), WIDTH);

    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_STACKED), ERROR_NONE);
    CHECK(first.build());
    CHECK(second.build());
    CHECK_LT(get_width(second.root), WIDTH);

    REQUIRE_EQ(window_manager_set_mode(WINDOW_MODE_SINGLE), ERROR_NONE);
    CHECK_FALSE(first.build());
    CHECK(second.build());
    CHECK_EQ(get_width(second.root), WIDTH);
}

TEST_CASE("windows can start maximized, and get a smaller size with the maximize button") {
    Fixture fixture;
    TestWindow before(FIRST_APP);
    window_manager_set_open_maximized(true);
    TestWindow window(SECOND_APP);
    window_manager_set_open_maximized(false);
    CHECK_LT(get_width(before.root), WIDTH);
    CHECK_EQ(get_width(window.root), WIDTH);

    press_maximize(window.toolbar);
    CHECK_LT(get_width(window.root), WIDTH);
}

struct SecondPointer {
    lv_indev_t* indev = nullptr;
    lv_point_t point {};
    bool pressed = false;

    SecondPointer() {
        lvgl_lock();
        indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_user_data(indev, this);
        lv_indev_set_read_cb(indev, [](lv_indev_t* indev, lv_indev_data_t* data) {
            const auto* self = static_cast<SecondPointer*>(lv_indev_get_user_data(indev));
            data->point = self->point;
            data->state = self->pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        });
        lvgl_unlock();
    }

    ~SecondPointer() { unplug(); }

    void set(int32_t x, int32_t y, bool is_pressed) {
        lvgl_lock();
        point = { x, y };
        pressed = is_pressed;
        lvgl_unlock();
        delay_millis(100);
    }

    void unplug() {
        lvgl_lock();
        if (indev != nullptr) {
            lv_indev_delete(indev);
            indev = nullptr;
        }
        lvgl_unlock();
    }
};

static uint32_t get_sibling_count(const lv_obj_t* obj) {
    lvgl_lock();
    const uint32_t count = lv_obj_get_child_count(lv_obj_get_parent(obj));
    lvgl_unlock();
    return count;
}

TEST_CASE("a pointer doesn't end the resize or continue the drag of another one") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    const lv_obj_t* frame = move_from_edges(window);
    const lv_area_t before = get_area(frame);
    SecondPointer second;

    // The second one takes over the resize, so releasing the first one doesn't end it
    point(before.x2 + 4, before.y2 + 4, true);
    second.set(before.x2 + 4, before.y2 + 4, true);
    second.set(before.x2 + 24, before.y2 + 4, true);
    point(before.x2 + 4, before.y2 + 4, false);
    CHECK_EQ(get_area(frame).x2, before.x2);
    second.set(before.x2 + 44, before.y2 + 4, true);
    second.set(before.x2 + 44, before.y2 + 4, false);
    CHECK_EQ(get_area(frame).x2, before.x2 + 40);

    // The first one rests on the toolbar while the second one presses it elsewhere
    const lv_area_t toolbar = get_area(window.toolbar);
    const int32_t y = (toolbar.y1 + toolbar.y2) / 2;
    const int32_t middle = (toolbar.x1 + toolbar.x2) / 2;
    point(middle, y, true);
    second.set(middle + 60, y, true);
    CHECK_EQ(get_area(frame).x1, before.x1);
    second.set(middle + 60, y, false);
    point(middle, y, false);
    CHECK_EQ(get_area(frame).x1, before.x1);
}

TEST_CASE("unplugging a mouse during a resize cancels the resize") {
    Fixture fixture;
    TestWindow window(FIRST_APP);
    const lv_obj_t* frame = move_from_edges(window);
    const uint32_t widget_count = get_sibling_count(frame);
    const lv_area_t before = get_area(frame);
    SecondPointer mouse;
    mouse.set(before.x2 + 4, before.y2 + 4, true);
    mouse.set(before.x2 + 44, before.y2 + 4, true);
    CHECK_GT(get_sibling_count(frame), widget_count);
    mouse.unplug();
    CHECK_EQ(get_sibling_count(frame), widget_count);
    CHECK_EQ(get_area(frame).x2, before.x2);
}

TEST_CASE("the keys reach the status icons before the content of the focused window") {
    Fixture fixture;
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    lvgl_lock();
    lv_obj_t* icons = lvgl_statusbar_get_icon_container(system_bars_get_statusbar());
    lvgl_unlock();
    for (TestWindow* window : { &first, &second }) {
        REQUIRE_EQ(window_manager_show(window->id), ERROR_NONE);
        lvgl_lock();
        lv_group_t* group = lv_obj_get_group(window->textarea);
        CHECK_EQ(lv_group_get_obj_by_index(group, 0), lvgl_statusbar_get_window_container(system_bars_get_statusbar()));
        CHECK_EQ(lv_group_get_obj_by_index(group, 1), icons);
        lvgl_unlock();
    }
}

TEST_CASE("a window moves by buttons that are added to its header later") {
    Fixture fixture;
    TestWindow window(FIRST_APP, false);
    lvgl_lock();
    lv_obj_t* header = lv_obj_create(window.root);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_PCT(100), 60);
    lv_obj_t* close_button = lv_button_create(header);
    lv_label_create(close_button);
    window_manager_set_header(header, close_button);
    lv_obj_t* action = lv_button_create(header);
    lv_obj_set_pos(action, 200, 0);
    lv_obj_set_size(action, 60, 40);
    lv_obj_t* frame = lv_obj_get_parent(window.root);
    lvgl_unlock();
    const lv_area_t before = get_area(frame);
    const lv_area_t button = get_area(action);
    const lv_point_t start = { (button.x1 + button.x2) / 2, (button.y1 + button.y2) / 2 };
    point(start.x, start.y, true);
    point(start.x + 30, start.y + 50, true);
    point(start.x + 30, start.y + 50, false);
    const lv_area_t after = get_area(frame);
    CHECK_EQ(after.x1, before.x1 + 30);
    CHECK_EQ(after.y1, before.y1 + 50);
}

TEST_CASE("a window that loses the focus of a system bar doesn't focus a textarea instead") {
    Fixture fixture;
    TestWindow first(FIRST_APP);
    TestWindow second(SECOND_APP);
    lvgl_lock();
    int focused = 0;
    int defocused = 0;
    lv_obj_add_event_cb(second.textarea, count_event, LV_EVENT_FOCUSED, &focused);
    lv_obj_add_event_cb(second.textarea, count_event, LV_EVENT_DEFOCUSED, &defocused);
    lv_group_focus_obj(lvgl_statusbar_get_icon_container(system_bars_get_statusbar()));
    lvgl_unlock();
    REQUIRE_EQ(window_manager_show(first.id), ERROR_NONE);
    lvgl_lock();
    CHECK_FALSE(lv_obj_has_state(second.textarea, LV_STATE_FOCUSED));
    CHECK_EQ(focused, defocused);
    lvgl_unlock();
}

TEST_CASE("nested children of a header get the callbacks to move the window once") {
    Fixture fixture;
    TestWindow window(FIRST_APP, false);
    lvgl_lock();
    lv_obj_t* header = lv_obj_create(window.root);
    lv_obj_t* close_button = lv_button_create(header);
    lv_label_create(close_button);
    window_manager_set_header(header, close_button);
    lv_obj_t* row = lv_obj_create(header);
    const uint32_t row_events = lv_obj_get_event_count(row);
    lv_obj_t* nested = lv_obj_create(row);
    CHECK_EQ(lv_obj_get_event_count(nested), row_events);
    // This sends the same event without a child
    lv_obj_set_parent(nested, header);
    lvgl_unlock();
}
