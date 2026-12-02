// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <tactility/drivers/battery.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(simple_battery, struct BatteryConfig)

#ifdef __cplusplus
}
#endif
