// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>

#include <tactility/device.h>
#include <tactility/drivers/gpio.h>
#include <tactility/error.h>

struct StickyPowerConfig {
    struct GpioPinSpec pin_power_hold;
    struct GpioPinSpec pin_power_lock;
    struct GpioPinSpec pin_charge_status;
    struct GpioPinSpec pin_external_power;
    struct GpioPinSpec pin_epd_enable;
    struct GpioPinSpec pin_touch_enable;
    struct GpioPinSpec pin_touch_reset;
    struct GpioPinSpec pin_mic_enable;
    struct GpioPinSpec pin_sd_enable;
    struct GpioPinSpec pin_buzzer;
};

/**
 * @brief Called from the board module's start callback, before any devicetree device starts.
 *
 * Re-drives the power latch high and releases every GPIO hold left behind by the previous
 * deep sleep. This must run before the gpio-hogs configure the same pins.
 */
void sticky_power_board_init();

/**
 * @brief Reads whether the battery is currently charging (USB present and STAT low).
 */
error_t sticky_power_is_charging(struct Device* device, bool* charging);

/**
 * @brief Drives every peripheral rail low and cuts the power latch.
 *
 * Restarts the board when external power keeps it alive (for example with USB attached).
 * Returns ERROR_RESOURCE if the board is still powered and no restart happened.
 */
error_t sticky_power_power_off(struct Device* device);

#ifdef __cplusplus
}
#endif
