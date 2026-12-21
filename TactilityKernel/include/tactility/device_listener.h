#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

enum DeviceEvent {
    DEVICE_EVENT_STARTED,
    DEVICE_EVENT_STOPPING,
    DEVICE_EVENT_STOPPED,
    /** When device_remove() succeeds. The device is still constructed, and device_add() and device_destruct() fail until the listeners return. */
    DEVICE_EVENT_REMOVED,
    /**
     * When device_stop() fails after DEVICE_EVENT_STOPPING. The device still runs and can be used again.
     * device_is_stopping() stays true until the listeners return.
     */
    DEVICE_EVENT_STOP_FAILED,
};

typedef void (*DeviceListenerCallback)(
    struct Device *dev,
    enum DeviceEvent event,
    void* context
);

struct DeviceEventListener {
    DeviceListenerCallback callback;
    void* callback_context;
};

void device_listener_add(DeviceListenerCallback callback, void* context);

// Removes the (callback, context) pair added via device_listener_add(). Matches on context too,
// so removing one instance's listener doesn't remove another instance's that shares the callback.
void device_listener_remove(DeviceListenerCallback callback, void* context);

#ifdef __cplusplus
}
#endif
