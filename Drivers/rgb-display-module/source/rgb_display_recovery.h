// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <sdkconfig.h>

#include <tactility/error.h>

#include <esp_lcd_types.h>

// ESP-IDF only restarts the transmission after an underrun on the ESP32-S3
#if CONFIG_IDF_TARGET_ESP32S31
#define RGB_DISPLAY_HAS_RECOVERY 1
#endif

/**
 * Realigns the image after the DMA failed to deliver pixels in time (an underrun).
 * Without it, the image stays shifted, because the display doesn't skip the pixels that arrive late.
 */
struct RgbDisplayRecovery;

/** Called from a task after the transmission was restarted with the current frame buffer. */
typedef void (*RgbDisplayRecoveredFn)(void* context);

/** @return nullptr on failure */
RgbDisplayRecovery* rgb_display_recovery_create(esp_lcd_panel_handle_t panel, RgbDisplayRecoveredFn on_recovered, void* context);

void rgb_display_recovery_destroy(RgbDisplayRecovery* recovery);

/** Postpones a restart, including its callback. Hold this only while a frame buffer is submitted. */
void rgb_display_recovery_lock(RgbDisplayRecovery* recovery);

void rgb_display_recovery_unlock(RgbDisplayRecovery* recovery);

/** Call this from the VSYNC interrupt: a restart only fits between two frames. */
void rgb_display_recovery_on_vsync(RgbDisplayRecovery* recovery);
