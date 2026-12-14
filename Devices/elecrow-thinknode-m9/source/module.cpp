// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver thinknode_m9_keyboard_driver;
extern Driver thinknode_m9_gps_power_driver;

static Driver* const thinknode_m9_drivers[] = {
    &thinknode_m9_keyboard_driver,
    &thinknode_m9_gps_power_driver,
    nullptr
};

Module elecrow_thinknode_m9_module = {
    .name = "elecrow-thinknode-m9",
    .start = nullptr,
    .stop = nullptr,
    .drivers = thinknode_m9_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
