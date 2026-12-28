// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/device.h>
#include <tactility/event_internal.h>

/**
 * The deprecated subscriptions that callers own. Each has a queue subscription to a channel in `internal.subscription`,
 * and its bit in `bit` when it has that field.
 */
template <typename Subscription>
error_t legacy_event_subscribe(Subscription* sub, EventChannel* channel, const Device* device, TaskEventGroup* group, size_t depth) {
    if (event_is_subscribed(channel, sub->internal.subscription)) {
        return ERROR_INVALID_STATE;
    }
    const error_t error = event_subscribe_queue(channel, device, group, depth, &sub->internal.subscription);
    if (error != ERROR_NONE) {
        sub->internal.subscription = nullptr;
        return error;
    }
    if constexpr (requires { sub->bit; }) {
        sub->bit = event_subscription_get_bit(sub->internal.subscription);
    }
    return ERROR_NONE;
}

template <typename Subscription>
error_t legacy_event_unsubscribe(Subscription* sub, EventChannel* channel) {
    if (!event_is_subscribed(channel, sub->internal.subscription)) {
        return ERROR_NOT_FOUND;
    }
    event_unsubscribe(sub->internal.subscription);
    sub->internal.subscription = nullptr;
    return ERROR_NONE;
}

template <typename Subscription, typename Event>
error_t legacy_event_poll(Subscription* sub, Event* out_event) {
    if (sub->internal.subscription == nullptr) {
        return ERROR_TIMEOUT;
    }
    return event_poll(sub->internal.subscription, nullptr, out_event, sizeof(Event), nullptr);
}
