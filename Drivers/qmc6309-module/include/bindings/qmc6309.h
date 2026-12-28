// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/qmc6309.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(qmc6309, struct Qmc6309Config)

#ifdef __cplusplus
}
#endif
