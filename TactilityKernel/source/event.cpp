// SPDX-License-Identifier: Apache-2.0
#include <tactility/event_internal.h>

#include <tactility/OwnedMutex.hpp>
#include <tactility/check.h>
#include <tactility/code_range_internal.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/delay.h>
#include <tactility/Memory.hpp>
#include <tactility/time.h>

#include <atomic>
#include <cstring>

struct EventSubscription {
    EventChannel* channel;
    const void* source;
    // The next subscription of the channel, guarded by the mutex of the channel
    EventSubscription* next = nullptr;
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
    // References that keep the memory: the channel holds one, and every emit that is going to call the callback
    std::atomic<int> users { 1 };
    // The calls of the callback that are in progress
    std::atomic<int> active { 0 };

    // The code that the subscription belongs to, see code_range_disarm()
    const void* code = nullptr;
    // Guarded by disarmed_mutex, like `next` once the subscription is disarmed
    uint32_t disarmed_by = 0;

    EventSubscription(EventChannel* channel, const void* source) : channel(channel), source(source) {
        mutex_construct(&queue_mutex);
    }

    ~EventSubscription() {
        mutex_destruct(&queue_mutex);
    }
};

struct EventChannelInternal {
    Mutex mutex {};
    // A list in the order of subscribing
    EventSubscription* subscriptions = nullptr;
    // The next one in `channels`, never changes once it is in there
    EventChannelInternal* next = nullptr;

    EventChannelInternal() { mutex_construct(&mutex); }
};

namespace {

// All channels that were used. Channels are never removed.
std::atomic<EventChannelInternal*> channels { nullptr };

tt::OwnedMutex disarmed_mutex;
EventSubscription* disarmed_subscriptions = nullptr;

struct SlotHeader {
    uint64_t timestamp;
    const void* source;
    size_t size;
};

constexpr MemoryPolicy SLOT_POLICY = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = alignof(SlotHeader) };

/** The callbacks that run on this task, innermost first, so a callback can unsubscribe itself */
struct RunningCallback {
    EventSubscription* subscription;
    uint64_t timestamp;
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
        created->next = channels;
        while (!channels.compare_exchange_weak(created->next, created)) {
        }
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
    EventSubscription** link = &internal->subscriptions;
    while (*link != nullptr) {
        link = &(*link)->next;
    }
    *link = subscription;
    mutex_unlock(&internal->mutex);
    *out_subscription = subscription;
    return ERROR_NONE;
}

bool matches(const EventSubscription* subscription, const void* source) {
    return subscription->source == nullptr || subscription->source == source;
}

void enqueue(EventSubscription* subscription, uint64_t timestamp, const void* source, const void* data, size_t size) {
    mutex_lock(&subscription->queue_mutex);
    if (subscription->count == subscription->depth) {
        subscription->head = (subscription->head + 1) % subscription->depth;
        subscription->count--;
        subscription->lost = true;
    }
    const size_t index = (subscription->head + subscription->count) % subscription->depth;
    auto* slot = subscription->slots + index * slot_size(subscription->channel);
    *reinterpret_cast<SlotHeader*>(slot) = { timestamp, source, size };
    if (size > 0) {
        memcpy(slot + sizeof(SlotHeader), data, size);
    }
    subscription->count++;
    mutex_unlock(&subscription->queue_mutex);
    if (subscription->group != nullptr) {
        task_event_group_signal(subscription->group, subscription->bit);
    }
}

/** @return the number of callbacks of @a subscription that run on this task */
int running_here(const EventSubscription* subscription) {
    int count = 0;
    for (auto* running = running_callbacks; running != nullptr; running = running->outer) {
        count += running->subscription == subscription ? 1 : 0;
    }
    return count;
}

/** The address of the code that called the current function, from __builtin_return_address(0) */
const void* get_caller(void* return_address) {
#ifdef __XTENSA__
    // The top bits hold the window size of the call
    return reinterpret_cast<const void*>((reinterpret_cast<uintptr_t>(return_address) & 0x3fffffff) | 0x40000000);
#else
    return return_address;
#endif
}

/** Waits for the callback, except for calls that run on this task: they finish after this returns */
void wait_for_callback(const EventSubscription* subscription) {
    const int here = running_here(subscription);
    while (subscription->active > here) {
        delay_millis(1);
    }
}

template<typename Action>
void for_each_channel(Action action) {
    for (auto* internal = channels.load(); internal != nullptr; internal = internal->next) {
        action(internal);
    }
}

/** Removes one subscription of the range from the channel. @return nullptr when there is none */
EventSubscription* take_from_range(EventChannelInternal* internal, const CodeRange* range) {
    mutex_lock(&internal->mutex);
    EventSubscription** link = &internal->subscriptions;
    while (*link != nullptr && !code_range_contains(range, (*link)->code)) {
        link = &(*link)->next;
    }
    EventSubscription* subscription = *link;
    if (subscription != nullptr) {
        *link = subscription->next;
        subscription->removed = true;
        // Can be gone already
        subscription->group = nullptr;
    }
    mutex_unlock(&internal->mutex);
    return subscription;
}

} // namespace

size_t event_disarm_range(const CodeRange* range, uint32_t owner) {
    size_t count = 0;
    for_each_channel([&](EventChannelInternal* internal) {
        while (auto* subscription = take_from_range(internal, range)) {
            wait_for_callback(subscription);
            mutex_lock(&disarmed_mutex.handle);
            subscription->disarmed_by = owner;
            subscription->next = disarmed_subscriptions;
            disarmed_subscriptions = subscription;
            mutex_unlock(&disarmed_mutex.handle);
            count++;
        }
    });
    return count;
}

void event_release_disarmed(uint32_t owner) {
    mutex_lock(&disarmed_mutex.handle);
    EventSubscription** link = &disarmed_subscriptions;
    while (*link != nullptr) {
        EventSubscription* subscription = *link;
        if (subscription->disarmed_by == owner) {
            *link = subscription->next;
            put(subscription);
        } else {
            link = &subscription->next;
        }
    }
    mutex_unlock(&disarmed_mutex.handle);
}

uint64_t event_get_running_timestamp() {
    return running_callbacks->timestamp;
}

bool event_is_subscribed(EventChannel* channel, const EventSubscription* subscription) {
    auto* internal = get_internal(channel);
    if (internal == nullptr) {
        return false;
    }
    mutex_lock(&internal->mutex);
    const EventSubscription* current = internal->subscriptions;
    while (current != nullptr && current != subscription) {
        current = current->next;
    }
    mutex_unlock(&internal->mutex);
    return current != nullptr;
}

error_t event_poll_with_timestamp(EventSubscription* subscription, const void** out_source, void* data, size_t size, size_t* out_size, uint64_t* out_timestamp) {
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
    if (out_timestamp != nullptr) {
        *out_timestamp = header.timestamp;
    }
    subscription->head = (subscription->head + 1) % subscription->depth;
    subscription->count--;
    mutex_unlock(&subscription->queue_mutex);
    return ERROR_NONE;
}

extern "C" {

void code_range_detach_event_groups(const CodeRange* range) {
    for_each_channel([range](EventChannelInternal* internal) {
        mutex_lock(&internal->mutex);
        for (auto* subscription = internal->subscriptions; subscription != nullptr; subscription = subscription->next) {
            if (code_range_contains(range, subscription->code)) {
                subscription->group = nullptr;
            }
        }
        mutex_unlock(&internal->mutex);
    });
}

error_t event_subscribe_callback(EventChannel* channel, const void* source, event_callback_t callback, void* context, EventSubscription** out_subscription) {
    auto* subscription = tt::newObject<EventSubscription>(channel, source);
    if (subscription == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    subscription->callback = callback;
    subscription->context = context;
    subscription->code = reinterpret_cast<const void*>(callback);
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
    if (group != nullptr && task_event_group_claim_bit(group, &subscription->bit) != ERROR_NONE) {
        destroy(subscription);
        return ERROR_RESOURCE;
    }
    subscription->group = group;
    subscription->code = get_caller(__builtin_return_address(0));
    return add(channel, subscription, out_subscription);
}

uint32_t event_subscription_get_bit(const EventSubscription* subscription) {
    return subscription->bit;
}

void event_subscription_detach_group(EventSubscription* subscription) {
    auto* internal = get_internal(subscription->channel);
    check(internal != nullptr);
    mutex_lock(&internal->mutex);
    subscription->group = nullptr;
    mutex_unlock(&internal->mutex);
}

error_t event_poll(EventSubscription* subscription, const void** out_source, void* data, size_t size, size_t* out_size) {
    return event_poll_with_timestamp(subscription, out_source, data, size, out_size, nullptr);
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
    if (subscription->removed) {
        // By code_range_disarm(), and code_range_release() frees it
        mutex_unlock(&internal->mutex);
        wait_for_callback(subscription);
        return ERROR_NONE;
    }
    EventSubscription** link = &internal->subscriptions;
    while (*link != subscription) {
        check(*link != nullptr);
        link = &(*link)->next;
    }
    *link = subscription->next;
    subscription->removed = true;
    mutex_unlock(&internal->mutex);

    // An emit that hasn't called the callback yet skips it
    wait_for_callback(subscription);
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
    const uint64_t timestamp = get_micros_since_boot();

    // Queues are filled under the lock, as that runs no caller code. Callbacks run after it.
    constexpr size_t INLINE_CALLBACKS = 8;
    EventSubscription* inline_callbacks[INLINE_CALLBACKS];
    EventSubscription** callbacks = inline_callbacks;
    size_t capacity = INLINE_CALLBACKS;
    size_t callback_count = 0;

    mutex_lock(&internal->mutex);
    for (auto* subscription = internal->subscriptions; subscription != nullptr; subscription = subscription->next) {
        if (!matches(subscription, source)) {
            continue;
        }
        if (subscription->callback == nullptr) {
            enqueue(subscription, timestamp, source, data, size);
        } else {
            callback_count++;
        }
    }
    if (callback_count > INLINE_CALLBACKS) {
        auto* allocated = static_cast<EventSubscription**>(memory_alloc_with_policy(callback_count * sizeof(EventSubscription*), &SLOT_POLICY));
        if (allocated != nullptr) {
            callbacks = allocated;
            capacity = callback_count;
        }
    }
    const bool out_of_memory = callback_count > capacity;
    callback_count = 0;
    for (auto* subscription = internal->subscriptions; subscription != nullptr && callback_count < capacity; subscription = subscription->next) {
        if (subscription->callback != nullptr && matches(subscription, source)) {
            subscription->users++;
            callbacks[callback_count++] = subscription;
        }
    }
    mutex_unlock(&internal->mutex);

    for (size_t i = 0; i < callback_count; i++) {
        auto* subscription = callbacks[i];
        // Counted before the check, so event_unsubscribe() either sees this call or prevents it
        subscription->active++;
        if (!subscription->removed) {
            RunningCallback running { subscription, timestamp, running_callbacks };
            running_callbacks = &running;
            subscription->callback(source, data, size, subscription->context);
            running_callbacks = running.outer;
        }
        subscription->active--;
        put(subscription);
    }
    if (callbacks != inline_callbacks) {
        memory_free(callbacks);
    }
    return out_of_memory ? ERROR_OUT_OF_MEMORY : ERROR_NONE;
}

} // extern "C"
