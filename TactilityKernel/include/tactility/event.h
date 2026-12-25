// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/error.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct TaskEventGroup;
struct EventChannelInternal;

/** A subscription to an event channel. Created by event_subscribe_callback() or event_subscribe_queue(). */
struct EventSubscription;

/**
 * Events of one kind, e.g. the key events of all keyboards. Define a channel statically with its name and the size
 * of its largest event. The kernel creates its internal state when the channel is first used.
 */
struct EventChannel {
    const char* name;
    /** The size of the largest event, in bytes */
    size_t max_size;
    /** Internal state of the kernel. Initialize it to NULL, and don't touch it. */
    struct EventChannelInternal* internal;
};

/**
 * Receives an event. It runs on the task that emits the event, without locks of the kernel, so it can subscribe,
 * unsubscribe (also itself) and emit.
 * @param[in] source the source that was passed to event_emit(), e.g. a device
 * @param[in] data the event, only valid during the call
 * @param[in] size the size of the event in bytes
 * @param[in] context the context of the subscription
 */
typedef void (*event_callback_t)(const void* source, const void* data, size_t size, void* context);

/**
 * Subscribes to a channel with a callback.
 * @param[in] channel the channel
 * @param[in] source only events from this source, or NULL for all
 * @param[in] callback called for every event
 * @param[in] context passed to @a callback
 * @param[out] out_subscription the subscription
 * @retval ERROR_NONE on success
 * @retval ERROR_OUT_OF_MEMORY the subscription couldn't be allocated
 */
error_t event_subscribe_callback(struct EventChannel* channel, const void* source, event_callback_t callback, void* context, struct EventSubscription** out_subscription);

/**
 * Subscribes to a channel with a queue, which is read with event_poll(). Every event signals a bit of @a group.
 * When the queue is full, the oldest event is dropped (see event_take_lost()). A depth of 1 keeps the latest event.
 * @param[in] channel the channel
 * @param[in] source only events from this source, or NULL for all
 * @param[in] group the group to signal, or NULL when the queue is only polled. It must outlive the subscription.
 * @param[in] depth the number of events that the queue holds, at least 1
 * @param[out] out_subscription the subscription
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT @a depth is 0
 * @retval ERROR_RESOURCE @a group has no free bit
 * @retval ERROR_OUT_OF_MEMORY the subscription couldn't be allocated
 */
error_t event_subscribe_queue(struct EventChannel* channel, const void* source, struct TaskEventGroup* group, size_t depth, struct EventSubscription** out_subscription);

/** @return the bit of the event group that a queue subscription signals, or 0 when it has no event group */
uint32_t event_subscription_get_bit(const struct EventSubscription* subscription);

/**
 * Makes a queue subscription stop using its event group, which isn't accessed anymore, not even to release its bit.
 * For an event group whose memory is already gone. The subscription can still be polled.
 */
void event_subscription_detach_group(struct EventSubscription* subscription);

/**
 * Takes the oldest event from a queue subscription. Call it until it returns ERROR_TIMEOUT after the bit was signalled.
 * Only one task polls a subscription.
 * @param[in] subscription a queue subscription
 * @param[out] out_source the source of the event, or NULL when not needed
 * @param[out] data receives the event
 * @param[in] size the size of @a data
 * @param[out] out_size the size of the event, or NULL when not needed
 * @retval ERROR_NONE an event was taken
 * @retval ERROR_TIMEOUT the queue is empty
 * @retval ERROR_BUFFER_OVERFLOW @a size is smaller than the event, which stays in the queue
 * @retval ERROR_INVALID_ARGUMENT @a subscription is a callback subscription
 */
error_t event_poll(struct EventSubscription* subscription, const void** out_source, void* data, size_t size, size_t* out_size);

/** @return true when events were dropped from the queue since the last call */
bool event_take_lost(struct EventSubscription* subscription);

/**
 * Ends a subscription and frees it. Waits until its callback isn't running on another task anymore, so the context
 * can be freed after this returns. Called from its own callback, it doesn't wait: the callback isn't called again.
 * Don't hold a lock that the callback takes.
 * @param[in] subscription the subscription. It's invalid after this call.
 * @retval ERROR_NONE on success
 */
error_t event_unsubscribe(struct EventSubscription* subscription);

/**
 * Sends an event to the subscriptions of a channel. Callbacks run on the calling task before this returns.
 * Not for interrupt handlers.
 * @param[in] channel the channel
 * @param[in] source the source of the event, e.g. a device, or NULL
 * @param[in] data the event, copied into the queues
 * @param[in] size the size of @a data, at most the max_size of the channel
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT @a size is larger than the max_size of the channel
 * @retval ERROR_OUT_OF_MEMORY the event couldn't be delivered to the callbacks
 */
error_t event_emit(struct EventChannel* channel, const void* source, const void* data, size_t size);

#ifdef __cplusplus
}
#endif
