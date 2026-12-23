// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/st25r3916.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(st25r3916, struct St25r3916Config)
DEFINE_DEVICETREE(st25r3916_i2c, struct St25r3916I2cConfig)

#ifdef __cplusplus
}
#endif
