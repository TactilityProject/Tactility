// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct Driver;

enum DriverEvent {
    /** After driver_add() succeeded, e.g. when a module with drivers is loaded */
    DRIVER_EVENT_ADDED,
};

/** Runs on the task that added the driver, without kernel locks held */
typedef void (*DriverListenerCallback)(struct Driver* driver, enum DriverEvent event, void* context);

void driver_listener_add(DriverListenerCallback callback, void* context);

/** Removes the (callback, context) pair that was added with driver_listener_add() */
void driver_listener_remove(DriverListenerCallback callback, void* context);

#ifdef __cplusplus
}
#endif
