#pragma once

#include <tactility/device_event.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*DeviceListenerCallback)(
    struct Device *dev,
    enum DeviceEvent event,
    void* context
);

struct DeviceEventListener {
    DeviceListenerCallback callback;
    void* callback_context;
};

/** @deprecated Use event_subscribe_callback() with device_event_channel() */
__attribute__((deprecated("Use event_subscribe_callback() with device_event_channel()")))
void device_listener_add(DeviceListenerCallback callback, void* context);

/**
 * Removes the (callback, context) pair added via device_listener_add().
 * Waits until the callback isn't running on another task anymore, so don't hold a lock that the callback takes.
 * @deprecated Use event_unsubscribe()
 */
__attribute__((deprecated("Use event_unsubscribe()")))
void device_listener_remove(DeviceListenerCallback callback, void* context);

#ifdef __cplusplus
}
#endif
