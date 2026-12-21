#include "doctest.h"

#include <lvgl.h>
#include <lvgl/devices/pointer.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/touch.h>

namespace {

struct FakeTouches {
    uint8_t count;
    uint16_t x[LVGL_POINTER_MAX_SLOTS];
    uint16_t y[LVGL_POINTER_MAX_SLOTS];
};

FakeTouches fakeTouches {};

error_t fakeReadData(Device*, TickType_t) {
    return ERROR_NONE;
}

bool fakeGetTouchedPoints(Device*, uint16_t* x, uint16_t* y, uint16_t*, uint8_t* pointCount, uint8_t maxPointCount) {
    const uint8_t count = fakeTouches.count < maxPointCount ? fakeTouches.count : maxPointCount;
    for (uint8_t i = 0; i < count; i++) {
        x[i] = fakeTouches.x[i];
        y[i] = fakeTouches.y[i];
    }
    *pointCount = count;
    return count > 0;
}

const TouchApi fakeTouchApi = {
    .enter_sleep = nullptr,
    .exit_sleep = nullptr,
    .read_data = fakeReadData,
    .get_touched_points = fakeGetTouchedPoints,
    .set_swap_xy = nullptr,
    .get_swap_xy = nullptr,
    .set_mirror_x = nullptr,
    .get_mirror_x = nullptr,
    .set_mirror_y = nullptr,
    .get_mirror_y = nullptr,
};

Driver fakeTouchDriver = {
    .name = "fake_touch_driver",
    .compatible = (const char*[]) { "pointer_test,fake_touch", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fakeTouchApi,
    .device_type = &TOUCH_TYPE,
    .internal = nullptr,
};

Device fakeTouchDevice {
    .name = "fake_touch_device",
    .config = nullptr,
    .parent = nullptr,
};

struct Fixture {
    lv_indev_t* indevs[LVGL_POINTER_MAX_SLOTS] {};

    Fixture() {
        fakeTouches = {};
        lv_init();
        lv_display_t* display = lv_display_create(320, 240);
        REQUIRE_EQ(driver_construct_add(&fakeTouchDriver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&fakeTouchDevice, "pointer_test,fake_touch"), ERROR_NONE);
        REQUIRE_EQ(lvgl_pointer_add(&fakeTouchDevice, display, LVGL_POINTER_MAX_SLOTS, indevs), ERROR_NONE);
    }

    ~Fixture() {
        lvgl_pointer_remove(indevs[0]);
        device_stop(&fakeTouchDevice);
        device_remove(&fakeTouchDevice);
        device_destruct(&fakeTouchDevice);
        driver_remove_destruct(&fakeTouchDriver);
        lv_deinit();
    }

    /** One round: every slot reads once, as LVGL's indev timers do. */
    void readRound() {
        for (auto* indev : indevs) {
            lv_indev_read(indev);
        }
    }
};

}

TEST_CASE("lvgl_pointer_get_touches reports nothing without fingers") {
    Fixture fixture;
    fixture.readRound();
    LvglPointerTouch touches[LVGL_POINTER_MAX_SLOTS];
    CHECK_EQ(lvgl_pointer_get_touches(fixture.indevs[0], touches, LVGL_POINTER_MAX_SLOTS), 0);
}

TEST_CASE("lvgl_pointer_get_touches reports every finger from any slot of the pool") {
    Fixture fixture;
    fakeTouches = { .count = 2, .x = { 40, 200 }, .y = { 50, 150 } };
    fixture.readRound();

    LvglPointerTouch touches[LVGL_POINTER_MAX_SLOTS];
    for (auto* indev : fixture.indevs) {
        REQUIRE_EQ(lvgl_pointer_get_touches(indev, touches, LVGL_POINTER_MAX_SLOTS), 2);
        CHECK_EQ(touches[0].slot, 0);
        CHECK_EQ(touches[0].point.x, 40);
        CHECK_EQ(touches[0].point.y, 50);
        CHECK_EQ(touches[1].slot, 1);
        CHECK_EQ(touches[1].point.x, 200);
        CHECK_EQ(touches[1].point.y, 150);
    }
}

TEST_CASE("lvgl_pointer_get_touches keeps a finger's slot when the controller reports the fingers in another order") {
    Fixture fixture;
    fakeTouches = { .count = 2, .x = { 40, 200 }, .y = { 50, 150 } };
    fixture.readRound();
    fakeTouches = { .count = 2, .x = { 205, 45 }, .y = { 140, 55 } };
    fixture.readRound();

    LvglPointerTouch touches[LVGL_POINTER_MAX_SLOTS];
    REQUIRE_EQ(lvgl_pointer_get_touches(fixture.indevs[0], touches, LVGL_POINTER_MAX_SLOTS), 2);
    CHECK_EQ(touches[0].slot, 0);
    CHECK_EQ(touches[0].point.x, 45);
    CHECK_EQ(touches[1].slot, 1);
    CHECK_EQ(touches[1].point.x, 205);
}

TEST_CASE("lvgl_pointer_get_touches drops a lifted finger and keeps the other one's slot") {
    Fixture fixture;
    fakeTouches = { .count = 2, .x = { 40, 200 }, .y = { 50, 150 } };
    fixture.readRound();
    fakeTouches = { .count = 1, .x = { 202 }, .y = { 152 } };
    fixture.readRound();

    LvglPointerTouch touches[LVGL_POINTER_MAX_SLOTS];
    REQUIRE_EQ(lvgl_pointer_get_touches(fixture.indevs[0], touches, LVGL_POINTER_MAX_SLOTS), 1);
    CHECK_EQ(touches[0].slot, 1);
    CHECK_EQ(touches[0].point.x, 202);
}

TEST_CASE("lvgl_pointer_get_touches writes at most max_count entries") {
    Fixture fixture;
    fakeTouches = { .count = 3, .x = { 10, 100, 200 }, .y = { 10, 100, 200 } };
    fixture.readRound();

    LvglPointerTouch touches[2];
    CHECK_EQ(lvgl_pointer_get_touches(fixture.indevs[0], touches, 2), 2);
}

TEST_CASE("lvgl_pointer_get_touches reports nothing for an indev of another kind") {
    lv_init();
    lv_display_create(320, 240);
    lv_indev_t* other = lv_indev_create();
    LvglPointerTouch touches[1];
    CHECK_EQ(lvgl_pointer_get_touches(other, touches, 1), 0);
    lv_indev_delete(other);
    lv_deinit();
}
