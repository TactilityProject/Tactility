// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Held while LVGL starts or stops, and while the UI moves to another default display.
 * Never take it while holding the LVGL lock.
 */
void lvgl_lifecycle_lock(void);
void lvgl_lifecycle_unlock(void);

/** Binds the displays and input devices to LVGL, and follows the ones that start and stop until lvgl_devices_detach() */
void lvgl_devices_attach(void);

/** Calls on_start of the configuration. Displays can start and stop in it. */
void lvgl_call_on_start(void);

/** Calls on_stop of the configuration. Displays can start and stop in it. */
void lvgl_call_on_stop(void);

/** Runs lvgl_call_on_start() on a task with a large enough stack, and waits for it */
void lvgl_start_ui(void);

/** Runs lvgl_call_on_stop() on a task with a large enough stack, and waits for it */
void lvgl_stop_ui(void);

void lvgl_devices_detach(void);

#ifdef __cplusplus
}
#endif
