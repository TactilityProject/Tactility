// SPDX-License-Identifier: Apache-2.0
#include <app/event.h>
#include <app/private/event.h>
#include <app/private/signal.h>
#include <app/scheduler.h>

#include <tactility/Memory.hpp>
#include <tactility/OwnedMutex.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/time.h>

#include <signal.h>

/** Separate from AppEventSubscription, because that can be on the stack of an app that ended without unsubscribing */
struct SubscriptionNode {
    AppEventSubscription* subscription;
    AppInstanceId app_instance_id;
    SubscriptionNode* next;
};

/**
 * Singly-linked list of subscriptions, keyed by app_instance_id.
 * Guarded by a single coarse-grained mutex, notifying a subscriber here never invokes caller code
 * (just a struct copy and a task_event_group_signal), so there is no reentrancy concern requiring a snapshot-then-unlock dance.
 */
static SubscriptionNode* subscriptions = nullptr;

static tt::OwnedMutex subscriptions_mutex;

extern "C" {

error_t app_event_subscribe_with_app_id(AppEventSubscription* sub, TaskEventGroup* event_group, AppInstanceId app_instance_id) {
    uint32_t bit;
    error_t claim_result = task_event_group_claim_bit(event_group, &bit);
    if (claim_result != ERROR_NONE) {
        return claim_result;
    }

    auto* node = tt::newObject<SubscriptionNode>(SubscriptionNode { sub, app_instance_id, nullptr });
    if (node == nullptr) {
        task_event_group_release_bit(event_group, bit);
        return ERROR_OUT_OF_MEMORY;
    }

    mutex_lock(&subscriptions_mutex.handle);

    for (const auto* current = subscriptions; current != nullptr; current = current->next) {
        if (current->subscription == sub) {
            mutex_unlock(&subscriptions_mutex.handle);
            tt::deleteObject(node);
            task_event_group_release_bit(event_group, bit);
            return ERROR_INVALID_STATE;
        }
    }

    sub->bit = bit;
    sub->internal.app_instance_id = app_instance_id;
    sub->internal.event_group = event_group;
    sub->internal.head = 0;
    sub->internal.count = 0;
    node->next = subscriptions;
    subscriptions = node;
    mutex_unlock(&subscriptions_mutex.handle);

    // The app was told to close before it could receive the event
    if (app_signal_take_pending(app_instance_id, SIGTERM)) {
        app_event_emit_close(app_instance_id);
    }
    return ERROR_NONE;
}

error_t app_event_subscribe(AppEventSubscription* sub, TaskEventGroup* event_group) {
    return app_event_subscribe_with_app_id(sub, event_group, app_scheduler_current_app_id());
}

error_t app_event_unsubscribe(AppEventSubscription* sub) {
    mutex_lock(&subscriptions_mutex.handle);
    SubscriptionNode** link = &subscriptions;
    while (*link != nullptr && (*link)->subscription != sub) {
        link = &(*link)->next;
    }
    SubscriptionNode* node = *link;
    if (node != nullptr) {
        *link = node->next;
    }
    mutex_unlock(&subscriptions_mutex.handle);

    if (node == nullptr) {
        return ERROR_NOT_FOUND;
    }
    tt::deleteObject(node);
    task_event_group_release_bit(sub->internal.event_group, sub->bit);
    return ERROR_NONE;
}

size_t app_event_remove_all(AppInstanceId app_instance_id) {
    size_t count = 0;
    mutex_lock(&subscriptions_mutex.handle);
    SubscriptionNode** link = &subscriptions;
    while (*link != nullptr) {
        SubscriptionNode* node = *link;
        if (node->app_instance_id == app_instance_id) {
            *link = node->next;
            tt::deleteObject(node);
            count++;
        } else {
            link = &node->next;
        }
    }
    mutex_unlock(&subscriptions_mutex.handle);
    return count;
}

error_t app_event_emit(AppInstanceId app_instance_id, const AppEvent* event) {
    AppEvent stamped_event = *event;
    stamped_event.timestamp = get_micros_since_boot();

    error_t result = ERROR_NOT_FOUND;

    mutex_lock(&subscriptions_mutex.handle);
    for (const auto* node = subscriptions; node != nullptr; node = node->next) {
        if (node->app_instance_id != app_instance_id) {
            continue;
        }
        AppEventSubscription* sub = node->subscription;

        if (sub->internal.count >= APP_EVENT_QUEUE_CAPACITY) {
            result = ERROR_RESOURCE;
            continue;
        }

        uint8_t tail = (sub->internal.head + sub->internal.count) % APP_EVENT_QUEUE_CAPACITY;
        sub->internal.queue[tail] = stamped_event;
        sub->internal.count++;
        if (result != ERROR_RESOURCE) {
            result = ERROR_NONE;
        }
        task_event_group_signal(sub->internal.event_group, sub->bit);
    }
    mutex_unlock(&subscriptions_mutex.handle);

    return result;
}

static bool try_pop(AppEventSubscription* sub, AppEvent* out_event) {
    mutex_lock(&subscriptions_mutex.handle);
    bool has_event = sub->internal.count > 0;
    if (has_event) {
        *out_event = sub->internal.queue[sub->internal.head];
        sub->internal.head = (sub->internal.head + 1) % APP_EVENT_QUEUE_CAPACITY;
        sub->internal.count--;
    }
    mutex_unlock(&subscriptions_mutex.handle);
    return has_event;
}

error_t app_event_poll(AppEventSubscription* sub, AppEvent* out_event) {
    return try_pop(sub, out_event) ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t app_event_emit_close(AppInstanceId instance_id) {
    AppEvent event { .type = APP_EVENT_CLOSE, .timestamp = 0, .result = {} };
    return app_event_emit(instance_id, &event);
}

} // extern "C"
