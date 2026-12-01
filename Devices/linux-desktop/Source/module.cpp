#include "LinuxDesktop.h"
#include "drivers/DrmDisplay.h"
#include "drivers/EvdevInput.h"

#include <sdl/sdl_display.h>

#include <lvgl/devices/display.h>
#include <lvgl/theme.h>

#include <tactility/device.h>
#include <tactility/device_listener.h>
#include <tactility/driver.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/module.h>

#include <cstring>

constexpr auto* TAG = "LinuxDesktop";

extern "C" {
extern Driver linux_power_supply_driver;
extern Driver drm_display_driver;
extern Driver evdev_touch_driver;
extern Driver evdev_mouse_driver;
extern Driver evdev_keyboard_driver;

static Driver* const linux_desktop_drivers[] = {
    &linux_power_supply_driver,
    &drm_display_driver,
    &evdev_touch_driver,
    &evdev_mouse_driver,
    &evdev_keyboard_driver,
    nullptr
};
}

static SdlDisplayConfig sdl_display_config = {};
static Device display_device {};
static Device backlight_device {};
static Device audio_device {};
static Device touch_device {};
static Device mouse_device {};
static Device keyboard_device {};
static Device power_supply_device {};

static bool construct_add_start(Device* device, Device* parent, const char* name, const void* config, const char* compatible) {
    device->address = 0;
    device->name = name;
    device->config = config;
    device->parent = nullptr;
    device->internal = nullptr;

    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to construct %s: %s", name, error_to_string(error));
        return false;
    }

    device_set_parent(device, parent);

    Driver* driver = driver_find_compatible(compatible);
    if (driver == nullptr) {
        LOG_E(TAG, "No driver registered for %s", compatible);
        device_destruct(device);
        return false;
    }
    device_set_driver(device, driver);

    if (device_add(device) != ERROR_NONE) {
        LOG_E(TAG, "Failed to add %s", name);
        device_destruct(device);
        return false;
    }

    if (device_start(device) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start %s", name);
        device_remove(device);
        device_destruct(device);
        return false;
    }

    return true;
}

static Device* root_device = nullptr;

static void stop_remove(Device* device) {
    device_stop(device);
    device_remove(device);
    device_destruct(device);
}

static bool touch_added = false;
static bool mouse_added = false;
static bool keyboard_added = false;

/** Adds or removes an input device to match whether the host has one of its kind */
static void update_input_device(Device* device, bool* added, bool present, const char* name, const char* compatible) {
    if (present && !*added) {
        *added = construct_add_start(device, root_device, name, nullptr, compatible);
    } else if (!present && *added) {
        stop_remove(device);
        *device = {};
        *added = false;
    }
}

static void update_input_devices(linux_desktop::EvdevDevices devices) {
    update_input_device(&touch_device, &touch_added, devices.touch, "touch0", "tactility,evdev-touch");
    update_input_device(&mouse_device, &mouse_added, devices.mouse, "mouse0", "tactility,evdev-mouse");
    update_input_device(&keyboard_device, &keyboard_added, devices.keyboard, "keyboard0", "tactility,evdev-keyboard");
}

// Root is started after all dts_modules, so the devices are created when it reports DEVICE_EVENT_STARTED
static void on_root_started(Device* device, DeviceEvent event, void* context) {
    if (event != DEVICE_EVENT_STARTED || strcmp(device->name, "/") != 0) {
        return;
    }

    if (linux_desktop::getMode() == linux_desktop::Mode::Kiosk) {
        construct_add_start(&display_device, device, "display0", linux_desktop::getDrmDisplay(), "tactility,drm-display");
        root_device = device;
        // Input devices come and go, e.g. a Bluetooth keyboard that connects after the start
        update_input_devices(linux_desktop::evdev_input_start(linux_desktop::getWidth(), linux_desktop::getHeight(), update_input_devices));
    } else {
        sdl_display_config = {
            linux_desktop::getWidth(),
            linux_desktop::getHeight(),
            false,
            linux_desktop::isFullscreen(),
            true
        };
        construct_add_start(&display_device, device, "display0", &sdl_display_config, "tactility,sdl-display");
        construct_add_start(&backlight_device, &display_device, "backlight0", nullptr, "tactility,sdl-backlight");
        construct_add_start(&touch_device, device, "touch0", nullptr, "tactility,sdl-touch");
        construct_add_start(&keyboard_device, device, "keyboard0", nullptr, "tactility,sdl-keyboard");
    }
    // SDL plays audio without a desktop too
    construct_add_start(&audio_device, device, "audio0", nullptr, "tactility,sdl-audio");
    construct_add_start(&power_supply_device, device, "power0", nullptr, "tactility,linux-power-supply");
}

extern "C" {

static error_t start() {
    lvgl_theme_set_default_density(100, 100);
    lvgl_display_set_default_dpi(linux_desktop::getDpi());
    lvgl_theme_set_default_font_size(linux_desktop::getFontSize());
    device_listener_add(on_root_started, nullptr);
    return ERROR_NONE;
}

static error_t stop() {
    device_listener_remove(on_root_started, nullptr);
    return ERROR_NONE;
}

Module linux_desktop_module = {
    .name = "linux-desktop",
    .start = start,
    .stop = stop,
    .drivers = linux_desktop_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

}
