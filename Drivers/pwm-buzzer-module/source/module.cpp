// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver pwm_buzzer_driver;

static Driver* const pwm_buzzer_drivers[] = {
    &pwm_buzzer_driver,
    nullptr
};

Module pwm_buzzer_module = {
    .name = "pwm-buzzer",
    .start = nullptr,
    .stop = nullptr,
    .drivers = pwm_buzzer_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
