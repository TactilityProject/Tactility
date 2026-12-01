// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver bluez_bluetooth_driver;

static Driver* const bluez_drivers[] = {
    &bluez_bluetooth_driver,
    nullptr
};

Module bluez_module = {
    .name = "bluez",
    .start = nullptr,
    .stop = nullptr,
    .drivers = bluez_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

}
