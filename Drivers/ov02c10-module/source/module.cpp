// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver ov02c10_driver;

static Driver* const ov02c10_drivers[] = {
    &ov02c10_driver,
    nullptr
};

Module ov02c10_module = {
    .name = "ov02c10",
    .start = nullptr,
    .stop = nullptr,
    .drivers = ov02c10_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
