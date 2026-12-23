// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/pn532.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(pn532, struct Pn532Config)

#ifdef __cplusplus
}
#endif
