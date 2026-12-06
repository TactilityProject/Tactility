// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/pwm_buzzer.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(pwm_buzzer, struct PwmBuzzerConfig)

#ifdef __cplusplus
}
#endif
