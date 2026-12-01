// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver sdl_display_driver;
extern Driver sdl_backlight_driver;
extern Driver sdl_audio_driver;
extern Driver sdl_touch_driver;
extern Driver sdl_keyboard_driver;

static Driver* const sdl_drivers[] = {
    &sdl_display_driver,
    &sdl_backlight_driver,
    &sdl_audio_driver,
    &sdl_touch_driver,
    &sdl_keyboard_driver,
    nullptr
};

Module sdl_module = {
    .name = "sdl",
    .start = nullptr,
    .stop = nullptr,
    .drivers = sdl_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

}
