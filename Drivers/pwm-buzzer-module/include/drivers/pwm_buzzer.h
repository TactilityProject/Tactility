// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#include <tactility/device.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PwmBuzzerConfig {
    /** PWM device that drives the buzzer */
    struct Device* pwm;
    /** Duty cycle while a note is playing, in percent */
    uint8_t duty_percent;
};

#ifdef __cplusplus
}
#endif
