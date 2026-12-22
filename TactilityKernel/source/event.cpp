// SPDX-License-Identifier: Apache-2.0
#include <tactility/event.h>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/delay.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>

struct EventSubscription {
    EventChannel* channel;
    const void* source;
    event_callback_t callback = nullptr;
    void* context = nullptr;

    TaskEventGroup* group = nullptr;
    uint32_t bit = 0;
    // The queue: `depth` slots of a SlotHeader and `max_size` bytes of data, guarded by `queue_mutex`
    Mutex queue_mutex {};
    uint8_t* slots = nullptr;
    size_t depth = 0;
    size_t head = 0;
    size_t count = 0;
    bool lost = false;

    // Set under the mutex of the channel when the subscription leaves the channel
    std::atomic<bool> removed { false };
    // The channel holds one, and every emit that calls the callback holds one
    std::atomic<int> users { 1 };

    EventSubscription(EventChannel* channel, const void* source) : channel(channel), source(source) {
        mutex_construct(&queue_mutex);
    }

    ~EventSubscription() {
        mutex_destruct(&queue_mutex);
    }
};

struct EventChannelInternal {
    Mutex mutex {};
    tt::std::vector<EventSubscription*> subscriptions {};

    EventChannelInternal() { mutex_construct(&mutex); }
};

namespace {

struct SlotHeader {
    const void* source;
    size_t size;
};

constexpr MemoryPolicy SLOT_POLICY = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = alignof(SlotHeader) };

/** The callbacks that run on this task, innermost first, so a callback can unsubscribe itself */
struct RunningCallback {
    EventSubscription* subscription;
    RunningCallback* outer;
};

thread_local RunningCallback* running_callbacks = nullptr;

EventChannelInternal* get_internal(EventChannel* channel) {
    auto* internal = __atomic_load_n(&channel->internal, __ATOMIC_ACQUIRE);
    if (internal != nullptr) {
        return internal;
    }
    auto* created = tt::newObject<EventChannelInternal>();
    if (created == nullptr) {
        return nullptr;
    }
    if (__atomic_compare_exchange_n(&channel->internal, &internal, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return created;
    }
    // Another task created it first
    tt::deleteObject(created);
    return internal;
}

size_t slot_size(const EventChannel* channel) {
    const size_t size = sizeof(SlotHeader) + channel->max_size;
    return (size + alignof(SlotHeader) - 1) / alignof(SlotHeader) * alignof(SlotHeader);
}

void destroy(EventSubscription* subscription) {
    if (subscription->group != nullptr) {
        task_event_group_release_bit(subscription->group, subscription->bit);
    }
    if (subscription->slots != nullptr) {
        memory_free(subscription->slots);
    }
    tt::deleteObject(subscription);
}

void put(EventSubscription* subscription) {
    if (--subscription->users == 0) {
        destroy(subscription);
    }
}

error_t add(EventChannel* channel, EventSubscription* subscription, EventSubscription** out_subscription) {
    auto* internal = get_internal(channel);
    if (internal == nullptr) {
        destroy(subscription);
        return ERROR_OUT_OF_MEMORY;
    }
    mutex_lock(&internal->mutex);
    internal->subscriptions.push_back(subscription);
    mutex_unlock(&internal->mutex);
    *out_subscription = subscription;
    return ERROR_NONE;
}

bool matches(const EventSubscription* subscription, const void* source) {
    return subscription->source == nullptr || subscription->source == source;
}

void enqueue(EventSubscription* subscription, const void* source, const void* data, size_t size) {
    mutex_lock(&subscription->queue_mutex);
    if (subscription->count == subscription->depth) {
        subscription->head = (subscription->head + 1) % subscription->depth;
        subscription->count--;
        subscription->lost = true;
    }
    const size_t index = (subscription->head + subscription->count) % subscription->depth;
    auto* slot = subscription->slots + index * slot_size(subscription->channel);
    *reinterpret_cast<SlotHeader*>(slot) = { source, size };
    if (size > 0) {
        memcpy(slot + sizeof(SlotHeader), data, size);
    }
    subscription->count++;
    mutex_unlock(&subscription->queue_mutex);
    task_event_group_signal(subscription->group, subscription->bit);
}

/** @return the number of callbacks of @a subscription that run on this task */
int running_here(const EventSubscription* subscription) {
    int count = 0;
    for (auto* running = running_callbacks; running != nullptr; running = running->outer) {
        count += running->subscription == subscription ? 1 : 0;
    }
    return count;
}

} // namespace

extern "C" {

error_t event_subscribe_callback(EventChannel* channel, const void* source, event_callback_t callback, void* context, EventSubscription** out_subscription) {
    auto* subscription = tt::newObject<EventSubscription>(channel, source);
    if (subscription == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    subscription->callback = callback;
    subscription->context = context;
    return add(channel, subscription, out_subscription);
}

error_t event_subscribe_queue(EventChannel* channel, const void* source, TaskEventGroup* group, size_t depth, EventSubscription** out_subscription) {
    if (depth == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    auto* subscription = tt::newObject<EventSubscription>(channel, source);
    if (subscription == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    subscription->slots = static_cast<uint8_t*>(memory_alloc_with_policy(depth * slot_size(channel), &SLOT_POLICY));
    if (subscription->slots == nullptr) {
        destroy(subscription);
        return ERROR_OUT_OF_MEMORY;
    }
    subscription->depth = depth;
    if (task_event_group_claim_bit(group, &subscription->bit) != ERROR_NONE) {
        destroy(subscription);
        return ERROR_RESOURCE;
    }
    subscription->group = group;
    return add(channel, subscription, out_subscription);
}

uint32_t event_subscription_get_bit(const EventSubscription* subscription) {
    return subscription->bit;
}

error_t event_poll(EventSubscription* subscription, const void** out_source, void* data, size_t size, size_t* out_size) {
    if (subscription->slots == nullptr) {
        return ERROR_INVALID_ARGUMENT;
    }
    mutex_lock(&subscription->queue_mutex);
    if (subscription->count == 0) {
        mutex_unlock(&subscription->queue_mutex);
        return ERROR_TIMEOUT;
    }
    const auto* slot = subscription->slots + subscription->head * slot_size(subscription->channel);
    const auto& header = *reinterpret_cast<const SlotHeader*>(slot);
    if (header.size > size) {
        mutex_unlock(&subscription->queue_mutex);
        return ERROR_BUFFER_OVERFLOW;
    }
    if (header.size > 0) {
        memcpy(data, slot + sizeof(SlotHeader), header.size);
    }
    if (out_source != nullptr) {
        *out_source = header.source;
    }
    if (out_size != nullptr) {
        *out_size = header.size;
    }
    subscription->head = (subscription->head + 1) % subscription->depth;
    subscription->count--;
    mutex_unlock(&subscription->queue_mutex);
    return ERROR_NONE;
}

bool event_take_lost(EventSubscription* subscription) {
    mutex_lock(&subscription->queue_mutex);
    const bool lost = subscription->lost;
    subscription->lost = false;
    mutex_unlock(&subscription->queue_mutex);
    return lost;
}

error_t event_unsubscribe(EventSubscription* subscription) {
    auto* internal = get_internal(subscription->channel);
    check(internal != nullptr);
    mutex_lock(&internal->mutex);
    auto& subscriptions = internal->subscriptions;
    const auto found = std::find(subscriptions.begin(), subscriptions.end(), subscription);
    check(found != subscriptions.end());
    subscriptions.erase(found);
    subscription->removed = true;
    mutex_unlock(&internal->mutex);

    // The callbacks that run on this task finish after this returns
    const int here = running_here(subscription);
    while (subscription->users > 1 + here) {
        delay_millis(1);
    }
    put(subscription);
    return ERROR_NONE;
}

error_t event_emit(EventChannel* channel, const void* source, const void* data, size_t size) {
    if (size > channel->max_size) {
        return ERROR_INVALID_ARGUMENT;
    }
    auto* internal = get_internal(channel);
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    // Queues are filled under the lock, as that runs no caller code. Callbacks run after it.
    constexpr size_t INLINE_CALLBACKS = 8;
    EventSubscription* inline_callbacks[INLINE_CALLBACKS];
    tt::std::vector<EventSubscription*> more_callbacks;
    size_t callback_count = 0;
    bool out_of_memory = false;

    mutex_lock(&internal->mutex);
    for (auto* subscription : internal->subscriptions) {
        if (!matches(subscription, source)) {
            continue;
        }
        if (subscription->callback == nullptr) {
            enqueue(subscription, source, data, size);
            continue;
        }
        if (callback_count >= INLINE_CALLBACKS) {
            if (more_callbacks.capacity() == 0) {
                more_callbacks.reserve(internal->subscriptions.size());
            }
            if (more_callbacks.capacity() == 0) {
                out_of_memory = true;
                continue;
            }
            more_callbacks.push_back(subscription);
        } else {
            inline_callbacks[callback_count] = subscription;
        }
        subscription->users++;
        callback_count++;
    }
    mutex_unlock(&internal->mutex);

    for (size_t i = 0; i < callback_count; i++) {
        auto* subscription = i < INLINE_CALLBACKS ? inline_callbacks[i] : more_callbacks[i - INLINE_CALLBACKS];
        if (!subscription->removed) {
            RunningCallback running { subscription, running_callbacks };
            running_callbacks = &running;
            subscription->callback(source, data, size, subscription->context);
            running_callbacks = running.outer;
        }
        put(subscription);
    }
    return out_of_memory ? ERROR_OUT_OF_MEMORY : ERROR_NONE;
}

} // extern "C"
