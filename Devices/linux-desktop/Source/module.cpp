#include "LinuxDesktop.h"
#include "LinuxSystemFirmware.h"
#include "drivers/DrmDisplay.h"
#include "drivers/EvdevInput.h"

#include <sdl/sdl_display.h>

#include <lvgl/devices/display.h>
#include <lvgl/theme.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/driver.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/module.h>
#include <tactility/event.h>
#include <tactility/system_event.h>

#include <cstring>

constexpr auto* TAG = "LinuxDesktop";

extern "C" {
extern Driver linux_power_driver;
extern Driver linux_power_supply_driver;
extern Driver drm_display_driver;
extern Driver evdev_touch_driver;
extern Driver evdev_mouse_driver;
extern Driver evdev_keyboard_driver;

static Driver* const linux_desktop_drivers[] = {
    &linux_power_driver,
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
static Device keyboard_device {};
static Device gamepads_device {};
static Device power_device {};
static Device power_supply_device {};

static bool construct_add_start(Device* device, Device* parent, const char* name, const void* config, const char* compatible) {
    device->address = 0;
    device->name = name;
    device->config = config;
    device->parent = nullptr;
    device->internal = nullptr;

    Driver* driver = driver_find_compatible(compatible);
    if (driver == nullptr) {
        LOG_E(TAG, "No driver registered for %s", compatible);
        return false;
    }

    const error_t error = device_construct_add_start_child(device, parent, driver, nullptr);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to start %s: %s", name, error_to_string(error));
        return false;
    }

    return true;
}

static Device* root_device = nullptr;

enum class InputState {
    Absent,
    Added,
    /** Stopped and removed, but still referenced (e.g. by standby), so not destructed yet */
    Removed
};

struct InputSlot {
    Device device {};
    InputState state = InputState::Absent;
    const char* name;
    const char* compatible;
};

static InputSlot touch_slot { .name = "touch0", .compatible = "tactility,evdev-touch" };
static InputSlot mouse_slot { .name = "mouse0", .compatible = "tactility,evdev-mouse" };
static InputSlot keyboard_slot { .name = "keyboard0", .compatible = "tactility,evdev-keyboard" };
// The changes come from the startup and from the input thread
static Mutex input_mutex {};

static void try_destruct(InputSlot* slot) {
    if (device_destruct(&slot->device) == ERROR_NONE) {
        slot->device = {};
        slot->state = InputState::Absent;
    } else {
        slot->state = InputState::Removed;
    }
}

/** Adds or removes an input device to match whether the host has one of its kind */
static void update_input_device(InputSlot* slot, bool present) {
    if (slot->state == InputState::Removed) {
        try_destruct(slot);
    }
    if (present && slot->state == InputState::Absent) {
        if (construct_add_start(&slot->device, root_device, slot->name, nullptr, slot->compatible)) {
            slot->state = InputState::Added;
        }
    } else if (!present && slot->state == InputState::Added) {
        // Otherwise it's tried again with the next update
        if (device_stop(&slot->device) == ERROR_NONE && device_remove(&slot->device) == ERROR_NONE) {
            try_destruct(slot);
        }
    }
}

static void update_input_devices(linux_desktop::EvdevDevices devices) {
    mutex_lock(&input_mutex);
    update_input_device(&touch_slot, devices.touch);
    update_input_device(&mouse_slot, devices.mouse);
    update_input_device(&keyboard_slot, devices.keyboard);
    mutex_unlock(&input_mutex);
}

// Root is started after all dts_modules, so the devices are created when it reports DEVICE_EVENT_STARTED
static void on_root_started(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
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
        if (construct_add_start(&display_device, device, "display0", &sdl_display_config, "tactility,sdl-display")) {
            construct_add_start(&backlight_device, &display_device, "backlight0", nullptr, "tactility,sdl-backlight");
        }
        construct_add_start(&touch_device, device, "touch0", nullptr, "tactility,sdl-touch");
        construct_add_start(&keyboard_device, device, "keyboard0", nullptr, "tactility,sdl-keyboard");
        construct_add_start(&gamepads_device, device, "gamepads0", nullptr, "tactility,sdl-gamepads");
    }
    // SDL plays audio without a desktop too
    construct_add_start(&audio_device, device, "audio0", nullptr, "tactility,sdl-audio");
    construct_add_start(&power_supply_device, device, "power0", nullptr, "tactility,linux-power-supply");
    construct_add_start(&power_device, device, "power-controller0", nullptr, "tactility,linux-power");
}

static EventSubscription* device_subscription = nullptr;
static EventSubscription* boot_completed_subscription = nullptr;

/** The computer manages its own network, so the services that wait for a connection start once the system booted */
static void on_boot_completed(const void*, const void*, size_t, void*) {
    NetworkConnectedEvent connected {};
    system_event_emit(KERNEL_EVENT_NETWORK_CONNECTED, &connected, sizeof(connected));
}

extern "C" {

static error_t start() {
    // First, because the desktop has no display without it
    const error_t error = event_subscribe_callback(device_event_channel(), nullptr, on_root_started, nullptr, &device_subscription);
    if (error != ERROR_NONE) {
        return error;
    }
    mutex_construct(&input_mutex);
    const error_t firmware_error = linux_desktop::systemFirmwareRegister();
    if (firmware_error != ERROR_NONE && firmware_error != ERROR_NOT_SUPPORTED) {
        LOG_W(TAG, "Failed to register the system firmware: %s", error_to_string(firmware_error));
    }
    event_subscribe_callback(system_event_channel(KERNEL_EVENT_BOOT_COMPLETED), nullptr, on_boot_completed, nullptr, &boot_completed_subscription);
    lvgl_theme_set_default_density(100, 100);
    lvgl_display_set_default_dpi(linux_desktop::getDpi());
    lvgl_theme_set_default_font_size(linux_desktop::getFontSize());
    return ERROR_NONE;
}

static error_t stop() {
    event_unsubscribe(device_subscription);
    device_subscription = nullptr;
    if (boot_completed_subscription != nullptr) {
        event_unsubscribe(boot_completed_subscription);
        boot_completed_subscription = nullptr;
    }
    linux_desktop::systemFirmwareUnregister();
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
