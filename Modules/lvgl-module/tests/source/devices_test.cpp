#include "doctest.h"

#include <lvgl.h>
#include <lvgl/devices/devices_private.h>
#include <lvgl/module.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/mouse.h>

extern "C" {

LvglModuleConfig lvgl_module_config {};

// These tests run without a theme
void lvgl_theme_deinit(void) {}

}

namespace {

error_t stopResult = ERROR_NONE;

error_t start(Device*) { return ERROR_NONE; }
error_t stop(Device*) { return stopResult; }

error_t readDelta(Device*, int32_t* dx, int32_t* dy) {
    *dx = 0;
    *dy = 0;
    return ERROR_NONE;
}

error_t getButtonPressed(Device*, uint8_t, bool* pressed) {
    *pressed = false;
    return ERROR_NONE;
}

const MouseApi mouseApi = {
    .button_count = 1,
    .read_delta = readDelta,
    .get_button_pressed = getButtonPressed,
    .read_wheel = nullptr,
};

Driver mouseDriver = {
    .name = "devices_test_mouse",
    .compatible = (const char*[]) { "devices_test,mouse", nullptr },
    .start_device = start,
    .stop_device = stop,
    .api = &mouseApi,
    .device_type = &MOUSE_TYPE,
    .internal = nullptr,
};

int countInputDevices() {
    int count = 0;
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr; indev = lv_indev_get_next(indev)) {
        count++;
    }
    return count;
}

struct Fixture {
    Device device = { .name = "devices_test_mouse0" };

    Fixture() {
        stopResult = ERROR_NONE;
        lv_init();
        lv_display_create(320, 240);
        REQUIRE_EQ(driver_construct_add(&mouseDriver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&device, "devices_test,mouse"), ERROR_NONE);
    }

    ~Fixture() {
        CHECK_EQ(device_stop_remove_destruct(&device), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&mouseDriver), ERROR_NONE);
        lvgl_devices_detach();
        lv_deinit();
    }
};

}

TEST_CASE("an input device is bound to LVGL while it's started") {
    Fixture fixture;
    lvgl_devices_attach();
    CHECK_EQ(countInputDevices(), 0);
    REQUIRE_EQ(device_start(&fixture.device), ERROR_NONE);
    CHECK_EQ(countInputDevices(), 1);
    REQUIRE_EQ(device_stop(&fixture.device), ERROR_NONE);
    CHECK_EQ(countInputDevices(), 0);
}

TEST_CASE("an input device that was started before LVGL is bound once, and doesn't hold a reference after it stopped") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.device), ERROR_NONE);
    lvgl_devices_attach();
    CHECK_EQ(countInputDevices(), 1);
}

TEST_CASE("an input device is bound to LVGL again when it fails to stop") {
    Fixture fixture;
    lvgl_devices_attach();
    REQUIRE_EQ(device_start(&fixture.device), ERROR_NONE);
    stopResult = ERROR_RESOURCE;
    CHECK_EQ(device_stop(&fixture.device), ERROR_RESOURCE);
    CHECK_EQ(countInputDevices(), 1);
    stopResult = ERROR_NONE;
}
