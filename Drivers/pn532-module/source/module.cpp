// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver pn532_driver;

static Driver* const pn532_drivers[] = {
    &pn532_driver,
    nullptr
};

Module pn532_module = {
    .name = "pn532",
    .start = nullptr,
    .stop = nullptr,
    .drivers = pn532_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
