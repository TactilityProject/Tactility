// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver qmc6309_driver;

static Driver* const qmc6309_drivers[] = {
    &qmc6309_driver,
    nullptr
};

Module qmc6309_module = {
    .name = "qmc6309",
    .start = nullptr,
    .stop = nullptr,
    .drivers = qmc6309_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

}
