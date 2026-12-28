#include "doctest.h"

#include <lvgl.h>
#include <lvgl/devices/mouse.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/mouse.h>

#include <vector>

namespace {

struct FakeMouse {
    int32_t wheel = 0;
    uint8_t buttons = 0;
};

FakeMouse fakeMouse {};
std::vector<uint32_t> receivedKeys;

error_t fakeReadDelta(Device*, int32_t* dx, int32_t* dy) {
    *dx = 0;
    *dy = 0;
    return ERROR_NONE;
}

error_t fakeGetButtonPressed(Device*, uint8_t index, bool* pressed) {
    *pressed = (fakeMouse.buttons & (1 << index)) != 0;
    return ERROR_NONE;
}

error_t fakeReadWheel(Device*, int32_t* delta) {
    *delta = fakeMouse.wheel;
    fakeMouse.wheel = 0;
    return ERROR_NONE;
}

const MouseApi fakeMouseApi = {
    .button_count = 3,
    .read_delta = fakeReadDelta,
    .get_button_pressed = fakeGetButtonPressed,
    .read_wheel = fakeReadWheel,
};

Driver fakeMouseDriver = {
    .name = "fake_mouse_driver",
    .compatible = (const char*[]) { "mouse_test,fake_mouse", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &fakeMouseApi,
    .device_type = &MOUSE_TYPE,
    .internal = nullptr,
};

Device fakeMouseDevice {
    .name = "fake_mouse_device",
    .config = nullptr,
    .parent = nullptr,
};

void onKey(lv_event_t* event) {
    receivedKeys.push_back(lv_event_get_key(event));
}

struct Fixture {
    lv_indev_t* indev = nullptr;
    lv_group_t* group = nullptr;

    Fixture() {
        fakeMouse = {};
        receivedKeys.clear();
        lv_init();
        lv_display_t* display = lv_display_create(320, 240);
        group = lv_group_create();
        lv_group_set_default(group);
        lv_obj_t* button = lv_button_create(lv_screen_active());
        lv_group_add_obj(group, button);
        lv_obj_add_event_cb(button, onKey, LV_EVENT_KEY, nullptr);
        REQUIRE_EQ(driver_construct_add(&fakeMouseDriver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add_start(&fakeMouseDevice, "mouse_test,fake_mouse"), ERROR_NONE);
        REQUIRE_EQ(lvgl_mouse_add(&fakeMouseDevice, display, &indev), ERROR_NONE);
    }

    ~Fixture() {
        lvgl_mouse_remove(indev);
        device_stop(&fakeMouseDevice);
        device_remove(&fakeMouseDevice);
        device_destruct(&fakeMouseDevice);
        driver_remove_destruct(&fakeMouseDriver);
        lv_group_delete(group);
        lv_deinit();
    }
};

}

TEST_CASE("lvgl mouse sends the wheel as arrow keys to the focused widget") {
    Fixture fixture;
    fakeMouse.wheel = 2;
    lv_indev_read(fixture.indev);
    fakeMouse.wheel = -1;
    lv_indev_read(fixture.indev);
    REQUIRE_EQ(receivedKeys.size(), 3);
    CHECK_EQ(receivedKeys[0], (uint32_t)LV_KEY_UP);
    CHECK_EQ(receivedKeys[1], (uint32_t)LV_KEY_UP);
    CHECK_EQ(receivedKeys[2], (uint32_t)LV_KEY_DOWN);
}

TEST_CASE("lvgl mouse sends Escape once per click of the secondary button") {
    Fixture fixture;
    fakeMouse.buttons = 1 << 1;
    lv_indev_read(fixture.indev);
    lv_indev_read(fixture.indev);
    fakeMouse.buttons = 0;
    lv_indev_read(fixture.indev);
    fakeMouse.buttons = 1 << 1;
    lv_indev_read(fixture.indev);
    REQUIRE_EQ(receivedKeys.size(), 2);
    CHECK_EQ(receivedKeys[0], (uint32_t)LV_KEY_ESC);
    CHECK_EQ(receivedKeys[1], (uint32_t)LV_KEY_ESC);
}

namespace {

lv_obj_t* secondButton = nullptr;
int secondButtonKeys = 0;

void focusNext(lv_event_t* event) {
    receivedKeys.push_back(lv_event_get_key(event));
    lv_group_focus_obj(secondButton);
}

void countKey(lv_event_t*) {
    secondButtonKeys++;
}

}

TEST_CASE("lvgl mouse sends each wheel step to the widget that is focused then") {
    Fixture fixture;
    lv_obj_t* first = lv_group_get_focused(fixture.group);
    REQUIRE(first != nullptr);
    lv_obj_remove_event_cb(first, onKey);
    lv_obj_add_event_cb(first, focusNext, LV_EVENT_KEY, nullptr);
    secondButton = lv_button_create(lv_screen_active());
    secondButtonKeys = 0;
    lv_group_add_obj(fixture.group, secondButton);
    lv_obj_add_event_cb(secondButton, countKey, LV_EVENT_KEY, nullptr);

    fakeMouse.wheel = -2;
    lv_indev_read(fixture.indev);
    CHECK_EQ(receivedKeys.size(), 1);
    CHECK_EQ(secondButtonKeys, 1);
}
