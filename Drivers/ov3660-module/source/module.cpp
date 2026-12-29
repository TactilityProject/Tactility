// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver ov3660_driver;

static Driver* const ov3660_drivers[] = {
    &ov3660_driver,
    nullptr
};

Module ov3660_module = {
    .name = "ov3660",
    .start = nullptr,
    .stop = nullptr,
    .drivers = ov3660_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
