// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/event.h>

/** @return the time of the event that the innermost callback on this task handles. Only call it from a callback. */
uint64_t event_get_running_timestamp();

/** event_poll() that also returns the time of the event */
error_t event_poll_with_timestamp(EventSubscription* subscription, const void** out_source, void* data, size_t size, size_t* out_size, uint64_t* out_timestamp);

/** @return whether @a subscription is in @a channel. It is only compared, so it can be any pointer. */
bool event_is_subscribed(EventChannel* channel, const EventSubscription* subscription);
