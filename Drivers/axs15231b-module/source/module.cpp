// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver axs15231b_display_driver;
extern Driver axs15231b_touch_driver;

static Driver* const axs15231b_drivers[] = {
    &axs15231b_display_driver,
    &axs15231b_touch_driver,
    nullptr
};

Module axs15231b_module = {
    .name = "axs15231b",
    .start = nullptr,
    .stop = nullptr,
    .drivers = axs15231b_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
