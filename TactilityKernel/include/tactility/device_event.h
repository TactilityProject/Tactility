// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/event.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

enum DeviceEvent {
    DEVICE_EVENT_STARTED,
    DEVICE_EVENT_STOPPING,
    DEVICE_EVENT_STOPPED,
    /** When device_remove() succeeds. The device is still constructed, and device_add() and device_destruct() fail until the callbacks return. */
    DEVICE_EVENT_REMOVED,
    /**
     * When device_stop() fails after DEVICE_EVENT_STOPPING. The device still runs and can be used again.
     * device_is_stopping() stays true until the callbacks return.
     */
    DEVICE_EVENT_STOP_FAILED,
};

/** The data of an event of device_event_channel() */
struct DeviceEventInfo {
    /** Holds no reference. It's valid during a callback, but can be gone when the event is read from a queue. */
    struct Device* device;
    enum DeviceEvent event;
};

/**
 * The lifecycle events of all devices, with the device as source and a DeviceEventInfo as data.
 * Callbacks run on the task that changes the device, without its lock held.
 */
struct EventChannel* device_event_channel(void);

#ifdef __cplusplus
}
#endif
