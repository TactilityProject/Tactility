// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver sht4x_driver;

static Driver* const sht4x_drivers[] = {
    &sht4x_driver,
    nullptr
};

extern const ModuleSymbol sht4x_module_symbols[];

Module sht4x_module = {
    .name = "sht4x",
    .start = nullptr,
    .stop = nullptr,
    .drivers = sht4x_drivers,
    .symbols = sht4x_module_symbols,
    .internal = nullptr
};

} // extern "C"
