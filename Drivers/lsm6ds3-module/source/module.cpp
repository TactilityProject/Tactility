// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver lsm6ds3_driver;

static Driver* const lsm6ds3_drivers[] = {
    &lsm6ds3_driver,
    nullptr
};

Module lsm6ds3_module = {
    .name = "lsm6ds3",
    .start = nullptr,
    .stop = nullptr,
    .drivers = lsm6ds3_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
