// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <vector>

#include <tactility/concurrent/mutex.h>
#include <tactility/driver_listener.h>
#include <tactility/driver_listener_internal.h>

namespace {

struct DriverEventListener {
    DriverListenerCallback callback;
    void* context;
};

struct DriverListenerLedger {
    std::vector<DriverEventListener> listeners;
    Mutex mutex {};

    DriverListenerLedger() { mutex_construct(&mutex); }
    ~DriverListenerLedger() { mutex_destruct(&mutex); }
};

DriverListenerLedger ledger;

} // namespace

extern "C" {

void driver_listener_add(DriverListenerCallback callback, void* context) {
    mutex_lock(&ledger.mutex);
    ledger.listeners.push_back(DriverEventListener { callback, context });
    mutex_unlock(&ledger.mutex);
}

void driver_listener_remove(DriverListenerCallback callback, void* context) {
    mutex_lock(&ledger.mutex);
    const auto iterator = std::ranges::find_if(ledger.listeners, [callback, context](const DriverEventListener& listener) {
        return listener.callback == callback && listener.context == context;
    });
    if (iterator != ledger.listeners.end()) {
        ledger.listeners.erase(iterator);
    }
    mutex_unlock(&ledger.mutex);
}

void driver_listener_notify(Driver* driver, DriverEvent event) {
    // Called without the lock, so a listener can add or remove listeners
    mutex_lock(&ledger.mutex);
    const std::vector<DriverEventListener> listeners = ledger.listeners;
    mutex_unlock(&ledger.mutex);
    for (const auto& listener : listeners) {
        listener.callback(driver, event, listener.context);
    }
}

} // extern "C"
