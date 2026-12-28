// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Ov02c10Config {
    /** I2C address (0x36) */
    uint8_t address;
};

#ifdef __cplusplus
}
#endif
