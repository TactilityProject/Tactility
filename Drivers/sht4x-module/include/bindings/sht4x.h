// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/sht4x.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(sht40, struct Sht4xConfig)
DEFINE_DEVICETREE(sht41, struct Sht4xConfig)
DEFINE_DEVICETREE(sht45, struct Sht4xConfig)

#ifdef __cplusplus
}
#endif
