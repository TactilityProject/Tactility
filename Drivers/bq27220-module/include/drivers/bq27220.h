// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

struct Bq27220Config {
    // Devicetree address hint (0x55 on the LilyGO T-Deck Max).
    uint8_t address;
    /**
     * When true, the power-supply child does not report IS_CHARGING. Use this on boards
     * where a dedicated charger driver already reports the real charger status, so the UI
     * does not show two conflicting charging indicators.
     */
    bool disable_charging_status;
};

#ifdef __cplusplus
}
#endif
