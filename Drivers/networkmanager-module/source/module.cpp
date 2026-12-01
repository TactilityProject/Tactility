// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver networkmanager_wifi_driver;

static Driver* const networkmanager_drivers[] = {
    &networkmanager_wifi_driver,
    nullptr
};

Module networkmanager_module = {
    .name = "networkmanager",
    .start = nullptr,
    .stop = nullptr,
    .drivers = networkmanager_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

}
