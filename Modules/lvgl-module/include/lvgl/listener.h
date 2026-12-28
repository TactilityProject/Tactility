// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Follows the starts and stops of LVGL.
 *
 * LVGL stops temporarily, e.g. for a fullscreen app that draws on the display itself or to apply a theme.
 * The callbacks also run when LVGL moves to another default display, as when the display stops. All of its
 * objects, timers and animations are gone then. Code that keeps any of them creates them in on_started and deletes
 * them in on_stopping.
 *
 * The callbacks run without the LVGL lock, on the task that starts or stops LVGL or that adds or removes the listener.
 * They must not add or remove listeners.
 */
struct LvglListener {
    /** LVGL started */
    void (*on_started)(void* context);
    /** LVGL is about to stop. It still works, also after this callback until all listeners were called. */
    void (*on_stopping)(void* context);
    /** Passed to the callbacks */
    void* context;
};

/**
 * @brief Adds a listener. Calls on_started before it returns when LVGL is running.
 * @warning Don't hold the LVGL lock.
 * @param[in] listener must stay valid until it's removed
 * @retval ERROR_NONE when the listener was added
 * @retval ERROR_INVALID_STATE when it was already added
 */
error_t lvgl_listener_add(struct LvglListener* listener);

/**
 * @brief Removes a listener. Calls on_stopping before it returns when LVGL is running.
 * No callback runs after this returns.
 * @warning Don't hold the LVGL lock.
 * @param[in] listener
 * @retval ERROR_NONE when the listener was removed
 * @retval ERROR_NOT_FOUND when it wasn't added
 */
error_t lvgl_listener_remove(struct LvglListener* listener);

#ifdef __cplusplus
}
#endif
