// SPDX-License-Identifier: Apache-2.0
#include <tactility/driver_listener.h>
#include <tactility/legacy_listeners.hpp>

namespace {

using Listeners = LegacyListeners<DriverListenerCallback>;

Listeners& listeners() {
    static Listeners instance;
    return instance;
}

void forward(const void*, const void* data, size_t, void* context) {
    const auto* info = static_cast<const DriverEventInfo*>(data);
    // The callback can remove its listener, which frees it
    const auto listener = *static_cast<const Listeners::Listener*>(context);
    listener.callback(info->driver, info->event, listener.context);
}

} // namespace

extern "C" {

void driver_listener_add(DriverListenerCallback callback, void* context) {
    listeners().add(driver_event_channel(), forward, callback, context);
}

void driver_listener_remove(DriverListenerCallback callback, void* context) {
    listeners().remove(callback, context);
}

} // extern "C"
