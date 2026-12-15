// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver elecrow_stc8_driver;

static Driver* const elecrow_stc8_drivers[] = {
    &elecrow_stc8_driver,
    nullptr
};

Module elecrow_stc8_module = {
    .name = "elecrow-stc8",
    .start = nullptr,
    .stop = nullptr,
    .drivers = elecrow_stc8_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
