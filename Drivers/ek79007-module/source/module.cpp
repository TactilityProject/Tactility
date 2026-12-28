// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver ek79007_driver;

static Driver* const ek79007_drivers[] = {
    &ek79007_driver,
    nullptr
};

Module ek79007_module = {
    .name = "ek79007",
    .start = nullptr,
    .stop = nullptr,
    .drivers = ek79007_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
