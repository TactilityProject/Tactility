// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/lsm6ds3.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(lsm6ds3tr_c, struct Lsm6ds3Config)
DEFINE_DEVICETREE(lsm6ds3, struct Lsm6ds3Config)

#ifdef __cplusplus
}
#endif
