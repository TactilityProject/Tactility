// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/driver_event.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Runs on the task that added the driver, without kernel locks held */
typedef void (*DriverListenerCallback)(struct Driver* driver, enum DriverEvent event, void* context);

/** @deprecated Use event_subscribe_callback() with driver_event_channel() */
__attribute__((deprecated("Use event_subscribe_callback() with driver_event_channel()")))
void driver_listener_add(DriverListenerCallback callback, void* context);

/**
 * Removes the (callback, context) pair that was added with driver_listener_add().
 * Waits until the callback isn't running on another task anymore, so don't hold a lock that the callback takes.
 * @deprecated Use event_unsubscribe()
 */
__attribute__((deprecated("Use event_unsubscribe()")))
void driver_listener_remove(DriverListenerCallback callback, void* context);

#ifdef __cplusplus
}
#endif
