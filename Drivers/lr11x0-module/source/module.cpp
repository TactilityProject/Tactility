// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver lr1110_driver;

static Driver* const lr11x0_drivers[] = {
    &lr1110_driver,
    nullptr
};

Module lr11x0_module = {
    .name = "lr11x0",
    .start = nullptr,
    .stop = nullptr,
    .drivers = lr11x0_drivers,
    .symbols = nullptr,
    .internal = nullptr,
};

} // extern "C"
