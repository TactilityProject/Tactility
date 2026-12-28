// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/event.h>
#include <tactility/Memory.hpp>

/** The listeners of a deprecated API, which are identified by their callback and context. Each has a subscription to a channel. */
template <typename Callback>
class LegacyListeners {

public:

    struct Listener {
        Callback callback;
        void* context;
        EventSubscription* subscription;
        Listener* next;
    };

    LegacyListeners() { mutex_construct(&mutex); }

    /** @param[in] forward gets the Listener as context, and calls its callback */
    void add(EventChannel* channel, event_callback_t forward, Callback callback, void* context) {
        auto* listener = tt::newObject<Listener>(Listener { callback, context, nullptr, nullptr });
        check(listener != nullptr);
        mutex_lock(&mutex);
        check(event_subscribe_callback(channel, nullptr, forward, listener, &listener->subscription) == ERROR_NONE);
        listener->next = first;
        first = listener;
        mutex_unlock(&mutex);
    }

    void remove(Callback callback, void* context) {
        mutex_lock(&mutex);
        Listener** link = &first;
        while (*link != nullptr && ((*link)->callback != callback || (*link)->context != context)) {
            link = &(*link)->next;
        }
        Listener* listener = *link;
        if (listener != nullptr) {
            *link = listener->next;
        }
        mutex_unlock(&mutex);
        if (listener != nullptr) {
            event_unsubscribe(listener->subscription);
            tt::deleteObject(listener);
        }
    }

private:

    Mutex mutex {};
    Listener* first = nullptr;
};
