// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/event.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Driver;

enum DriverEvent {
    /** After driver_add() succeeded, e.g. when a module with drivers is loaded */
    DRIVER_EVENT_ADDED,
};

/** The data of an event of driver_event_channel() */
struct DriverEventInfo {
    /** Valid during a callback, but can be gone when the event is read from a queue */
    struct Driver* driver;
    enum DriverEvent event;
};

/**
 * The events of all drivers, with the driver as source and a DriverEventInfo as data.
 * Callbacks run on the task that added the driver, without kernel locks held.
 */
struct EventChannel* driver_event_channel(void);

#ifdef __cplusplus
}
#endif
