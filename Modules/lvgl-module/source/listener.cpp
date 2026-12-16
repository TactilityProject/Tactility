// SPDX-License-Identifier: Apache-2.0
#include <lvgl/listener.h>
#include <lvgl/listener_private.h>

#include <tactility/concurrent/mutex.h>

#include <algorithm>
#include <vector>

namespace {

struct Listeners {
    std::vector<LvglListener*> items;
    bool started = false;
    /** Held during the callbacks, so a listener that was removed isn't called anymore */
    Mutex mutex {};

    Listeners() { mutex_construct(&mutex); }
    ~Listeners() { mutex_destruct(&mutex); }
};

Listeners listeners;

}

extern "C" {

error_t lvgl_listener_add(LvglListener* listener) {
    mutex_lock(&listeners.mutex);
    const bool exists = std::ranges::find(listeners.items, listener) != listeners.items.end();
    if (!exists) {
        listeners.items.push_back(listener);
        if (listeners.started) {
            listener->on_started(listener->context);
        }
    }
    mutex_unlock(&listeners.mutex);
    return exists ? ERROR_INVALID_STATE : ERROR_NONE;
}

error_t lvgl_listener_remove(LvglListener* listener) {
    mutex_lock(&listeners.mutex);
    const bool exists = std::erase(listeners.items, listener) > 0;
    if (exists && listeners.started) {
        listener->on_stopping(listener->context);
    }
    mutex_unlock(&listeners.mutex);
    return exists ? ERROR_NONE : ERROR_NOT_FOUND;
}

void lvgl_listeners_notify_started(void) {
    mutex_lock(&listeners.mutex);
    listeners.started = true;
    for (auto* listener : listeners.items) {
        listener->on_started(listener->context);
    }
    mutex_unlock(&listeners.mutex);
}

void lvgl_listeners_notify_stopping(void) {
    mutex_lock(&listeners.mutex);
    listeners.started = false;
    for (auto* listener : listeners.items) {
        listener->on_stopping(listener->context);
    }
    mutex_unlock(&listeners.mutex);
}

}
