// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

struct ElecrowStc8Config {
    /** The I2C address of the chip, which is 0x2F */
    uint8_t address;
};

#ifdef __cplusplus
}
#endif
