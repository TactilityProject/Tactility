// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Calls on_started of all listeners, and of the ones that are added from now on */
void lvgl_listeners_notify_started(void);

/** Calls on_stopping of all listeners */
void lvgl_listeners_notify_stopping(void);

#ifdef __cplusplus
}
#endif
