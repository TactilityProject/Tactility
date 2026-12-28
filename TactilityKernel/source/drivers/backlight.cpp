// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/backlight.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#define BACKLIGHT_DRIVER_API(driver) ((struct BacklightApi*)driver->api)

extern "C" {

error_t backlight_set_brightness(Device* device, uint8_t brightness) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return BACKLIGHT_DRIVER_API(driver)->set_brightness(device, brightness);
}

error_t backlight_set_brightness_default(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return BACKLIGHT_DRIVER_API(driver)->set_brightness_default(device);
}

error_t backlight_get_brightness(Device* device, uint8_t* out_brightness) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return BACKLIGHT_DRIVER_API(driver)->get_brightness(device, out_brightness);
}

uint8_t backlight_get_min_brightness(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    auto* function = BACKLIGHT_DRIVER_API(driver)->get_min_brightness;
    return function ? function(device) : 0;
}

uint8_t backlight_get_max_brightness(Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return 0;
    const auto* driver = device_get_driver(device);
    auto* function = BACKLIGHT_DRIVER_API(driver)->get_max_brightness;
    return function ? function(device) : 255;
}

const DeviceType BACKLIGHT_TYPE {
    .name = "backlight",
};

}
