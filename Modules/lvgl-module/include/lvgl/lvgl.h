// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#include <stdbool.h>

// Official LVGL library header
#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Affects LVGL widget style */
enum UiDensity {
    /** Ideal for very small non-touch screen devices (e.g. Waveshare S3 LCD 1.3") */
    LVGL_UI_DENSITY_COMPACT,
    /** Nothing was changed in the LVGL UI/UX */
    LVGL_UI_DENSITY_DEFAULT
};

/**
 * @brief Locks the LVGL mutex.
 *
 * This should be called before any LVGL API calls from threads other than the LVGL task.
 * It is a recursive mutex.
 * @warning It also locks while LVGL isn't running, e.g. in standby, when LVGL functions can't be called.
 * Use lvgl_try_lock() in code that can run then, such as services and timers.
 */
void lvgl_lock(void);

/**
 * @brief Tries to lock the LVGL mutex with a timeout.
 *
 * @param timeout Timeout in ticks: 0 doesn't wait, and portMAX_DELAY waits until the lock is available
 * @return true if the lock was acquired, false when it timed out or LVGL isn't running.
 */
bool lvgl_try_lock(uint32_t timeout);

/**
 * @brief Unlocks the LVGL mutex.
 */
void lvgl_unlock(void);

/**
 * @brief Unlocks the LVGL mutex as often as the calling task locked it, for a task that was interrupted while it held the lock.
 *
 * @return true if the calling task held the lock, false otherwise.
 */
bool lvgl_unlock_all(void);

/**
 * @brief Runs a function with the LVGL lock held, on the calling task.
 *
 * The function must not read files. The LVGL task can have its stack in external RAM.
 * @param[in] function the function to run
 * @param[in] argument passed to @a function
 */
void lvgl_run_on_task(void (*function)(void* argument), void* argument);

/**
 * @brief Keeps the displays that LVGL binds from rendering until lvgl_resume_rendering() is called.
 * The panel then keeps what was drawn on it without LVGL, e.g. a boot logo, until the first LVGL screen is ready.
 * @warning Call it before the LVGL module starts.
 */
void lvgl_pause_rendering_at_start(void);

/**
 * @brief Lets the displays render after lvgl_pause_rendering_at_start(), and redraws them completely.
 * Requires the LVGL lock.
 */
void lvgl_resume_rendering(void);

/**
 * @brief Checks if the LVGL module is currently running.
 *
 * @return true if running, false otherwise.
 */
bool lvgl_is_running(void);

/**
 * @brief Gets the UI density of the theme settings.
 * @deprecated Use lvgl_theme_get_size() and lvgl_theme_get_spacing() from <lvgl/theme.h>
 * @return the UI density
 */
__attribute__((deprecated("Use lvgl_theme_get_size() and lvgl_theme_get_spacing()")))
enum UiDensity lvgl_get_ui_density(void);

#ifdef __cplusplus
}
#endif
