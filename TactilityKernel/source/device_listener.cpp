// SPDX-License-Identifier: Apache-2.0
#include <tactility/device_listener.h>
#include <tactility/legacy_listeners.hpp>

namespace {

using Listeners = LegacyListeners<DeviceListenerCallback>;

Listeners& listeners() {
    static Listeners instance;
    return instance;
}

void forward(const void*, const void* data, size_t, void* context) {
    const auto* info = static_cast<const DeviceEventInfo*>(data);
    // The callback can remove its listener, which frees it
    const auto listener = *static_cast<const Listeners::Listener*>(context);
    listener.callback(info->device, info->event, listener.context);
}

} // namespace

extern "C" {

void device_listener_add(DeviceListenerCallback callback, void* context) {
    listeners().add(device_event_channel(), forward, callback, context);
}

void device_listener_remove(DeviceListenerCallback callback, void* context) {
    listeners().remove(callback, context);
}

} // extern "C"
