#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include <tactility/driver.h>

struct Cl32V4PowerConfig {
    uint8_t address;
    /** The "simple-battery" device used to derive POWER_SUPPLY_PROP_CAPACITY, NULL for a 1S LiPo */
    struct Device* monitored_battery;
};

extern struct Driver cl32_v4_power_driver;
extern struct Driver cl32_v4_power_supply_driver;
extern struct Driver cl32_v4_power_controller_driver;

#ifdef __cplusplus
}
#endif
