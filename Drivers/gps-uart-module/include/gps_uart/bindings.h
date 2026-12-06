// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <gps_uart/gps_uart.h>

#ifdef __cplusplus
extern "C" {
#endif

DEFINE_DEVICETREE(gps_generic, struct GpsUartConfig)

#ifdef __cplusplus
}
#endif
