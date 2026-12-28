#include "doctest.h"

#include <lvgl/module.h>
#include <lvgl/lvgl.h>
#include <lvgl_window_manager/dialog.h>
#include <lvgl_window_manager/window_manager.h>
#include <tactility/delay.h>
#include <tactility/module.h>

#include <atomic>
#include <cstring>
#include <initializer_list>

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

extern "C" lv_theme_t* lvgl_theme_init_for_display(lv_display_t* display, bool isMonoDisplay, bool supportsAnimations);

namespace {

std::atomic<bool> color_display_ready { false };

struct TouchState {
    std::atomic<int32_t> x { 0 };
    std::atomic<int32_t> y { 0 };
    std::atomic<bool> pressed { false };
};

TouchState touch;

void read_touch(lv_indev_t*, lv_indev_data_t* data) {
    data->point.x = touch.x.load();
    data->point.y = touch.y.load();
    data->state = touch.pressed.load() ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/** The theme changes the colours of pressed buttons */
void on_color_lvgl_start() {
    lv_display_t* display = lv_display_create(320, 240);
    if (display != nullptr) {
        lv_display_set_theme(display, lvgl_theme_init_for_display(display, false, true));
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, read_touch);
        lv_indev_set_display(indev, display);
    }
    color_display_ready.store(display != nullptr, std::memory_order_release);
}

bool wait_until(const std::atomic<bool>& value, uint32_t timeout_ms) {
    for (uint32_t elapsed_ms = 0; elapsed_ms < timeout_ms; elapsed_ms += 5) {
        if (value.load(std::memory_order_acquire)) {
            return true;
        }
        delay_millis(5);
    }
    return value.load(std::memory_order_acquire);
}

struct ColorResult {
    std::atomic<bool> received { false };
    WindowColorDialogResult result = WINDOW_COLOR_DIALOG_DISMISSED;
    uint32_t color = 0;
};

void on_color_result(WindowColorDialogResult result, uint32_t color, void* user_data) {
    auto* context = static_cast<ColorResult*>(user_data);
    context->result = result;
    context->color = color;
    context->received.store(true, std::memory_order_release);
}

lv_obj_t* find_palette_grid(lv_obj_t* obj) {
    const uint32_t count = lv_obj_get_child_count(obj);
    if (count == LV_PALETTE_LAST) {
        bool buttons = true;
        for (uint32_t i = 0; i < count; i++) {
            buttons &= lv_obj_check_type(lv_obj_get_child(obj, static_cast<int32_t>(i)), &lv_button_class);
        }
        if (buttons) {
            return obj;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        if (auto* found = find_palette_grid(lv_obj_get_child(obj, static_cast<int32_t>(i)))) {
            return found;
        }
    }
    return nullptr;
}

lv_obj_t* find_button(lv_obj_t* obj, const char* text) {
    if (lv_obj_check_type(obj, &lv_button_class) && lv_obj_get_child_count(obj) > 0) {
        auto* label = lv_obj_get_child(obj, 0);
        if (lv_obj_check_type(label, &lv_label_class) && strcmp(lv_label_get_text(label), text) == 0) {
            return obj;
        }
    }
    const uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; i++) {
        if (auto* found = find_button(lv_obj_get_child(obj, static_cast<int32_t>(i)), text)) {
            return found;
        }
    }
    return nullptr;
}

lv_obj_t* find_in_layers(lv_obj_t* (*find)(lv_obj_t*)) {
    for (lv_obj_t* root : { lv_screen_active(), lv_layer_top(), lv_layer_sys() }) {
        if (auto* found = find(root)) {
            return found;
        }
    }
    return nullptr;
}

/** Taps the centre of the widget with the pointer. Call it without the LVGL lock. */
void tap(lv_obj_t* obj) {
    lvgl_lock();
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    lvgl_unlock();
    touch.x = (area.x1 + area.x2) / 2;
    touch.y = (area.y1 + area.y2) / 2;
    touch.pressed = true;
    delay_millis(150);
    touch.pressed = false;
    delay_millis(150);
}

} // namespace

TEST_CASE("a palette colour is the result of the colour dialog") {
    color_display_ready.store(false, std::memory_order_release);
    lvgl_module_configure({
        .on_start = on_color_lvgl_start,
        .on_stop = nullptr,
        .task_priority = 1,
        .task_stack_size = 8192,
    });
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
    REQUIRE(wait_until(color_display_ready, 5000));
    REQUIRE_EQ(window_manager_start(), ERROR_NONE);
    const WindowId window = window_manager_create(301, nullptr, nullptr);
    REQUIRE_NE(window, 0);

    ColorResult result;
    // A palette colour, so the palette tab opens
    const uint32_t initial = lv_color_to_u32(lv_palette_main(LV_PALETTE_RED)) & 0xFFFFFF;
    const WindowColorDialogOptions options { .title = "Colour", .color = initial, .show_default_button = false };
    REQUIRE_EQ(window_manager_color_dialog(301, &options, on_color_result, &result), ERROR_NONE);

    lv_obj_t* grid = nullptr;
    for (int attempt = 0; attempt < 200 && grid == nullptr; attempt++) {
        delay_millis(10);
        lvgl_lock();
        grid = find_in_layers(find_palette_grid);
        lvgl_unlock();
    }
    REQUIRE(grid != nullptr);

    constexpr int32_t PICKED = 3;
    lvgl_lock();
    lv_obj_t* swatch = lv_obj_get_child(grid, PICKED);
    lv_obj_t* ok = find_in_layers([](lv_obj_t* root) { return find_button(root, "OK"); });
    lvgl_unlock();
    REQUIRE(ok != nullptr);
    tap(swatch);
    tap(ok);

    REQUIRE(wait_until(result.received, 5000));
    CHECK_EQ(result.result, WINDOW_COLOR_DIALOG_PICKED);
    CHECK_EQ(result.color, lv_color_to_u32(lv_palette_main(static_cast<lv_palette_t>(PICKED))) & 0xFFFFFF);

    window_manager_remove(window);
    window_manager_stop();
    delay_millis(20);
    lvgl_module.stop();
}
