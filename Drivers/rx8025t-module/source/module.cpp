// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver rx8025t_driver;

static Driver* const rx8025t_drivers[] = {
    &rx8025t_driver,
    nullptr
};

Module rx8025t_module = {
    .name = "rx8025t",
    .start = nullptr,
    .stop = nullptr,
    .drivers = rx8025t_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
