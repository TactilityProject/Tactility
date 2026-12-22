// SPDX-License-Identifier: Apache-2.0
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/drivers/button.h>
#include <tactility/error.h>
#include <tactility/legacy_event_subscription.hpp>

#define BUTTON_DRIVER_API(driver) ((struct ButtonApi*)driver->api)

static EventChannel event_channel = { .name = "button", .max_size = sizeof(ButtonEvent), .internal = nullptr };

/** A callback of the deprecated API. The entry is free when it has no callback. */
struct ButtonCallbackEntry {
    button_event_callback_t callback;
    void* context;
    /** nullptr while the callback is removed */
    EventSubscription* subscription;
};

struct ButtonCallbacks {
    Mutex mutex {};
    ButtonCallbackEntry entries[BUTTON_CALLBACK_CAPACITY] {};
    ButtonCallbacks() { mutex_construct(&mutex); }
    ~ButtonCallbacks() { mutex_destruct(&mutex); }
};

static ButtonCallbacks callbacks;

static void call_entry(const void* source, const void* data, size_t, void* context) {
    const auto* entry = static_cast<const ButtonCallbackEntry*>(context);
    entry->callback(static_cast<Device*>(const_cast<void*>(source)), static_cast<const ButtonEvent*>(data), entry->context);
}

extern "C" {

EventChannel* button_event_channel(void) {
    return &event_channel;
}

void button_emit_event(Device* device, ButtonEvent event) {
    event_emit(&event_channel, device, &event, sizeof(event));
}

error_t button_is_pressed(Device* device, bool* pressed) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    if (BUTTON_DRIVER_API(driver)->is_pressed == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return BUTTON_DRIVER_API(driver)->is_pressed(device, pressed);
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

error_t button_subscribe(Device* device, ButtonEventSubscription* sub) {
    return legacy_event_subscribe(sub, &event_channel, device, nullptr, BUTTON_EVENT_QUEUE_CAPACITY);
}

error_t button_unsubscribe(Device*, ButtonEventSubscription* sub) {
    return legacy_event_unsubscribe(sub, &event_channel);
}

error_t button_poll(Device*, ButtonEventSubscription* sub, ButtonEvent* out_event) {
    return legacy_event_poll(sub, out_event);
}

error_t button_callback_add(button_event_callback_t callback, void* context) {
    error_t result = ERROR_RESOURCE;
    mutex_lock(&callbacks.mutex);
    for (auto& entry : callbacks.entries) {
        if (entry.callback == nullptr) {
            entry = { callback, context, nullptr };
            result = event_subscribe_callback(&event_channel, nullptr, call_entry, &entry, &entry.subscription);
            if (result != ERROR_NONE) {
                entry = {};
            }
            break;
        }
    }
    mutex_unlock(&callbacks.mutex);
    return result;
}

error_t button_callback_remove(button_event_callback_t callback) {
    ButtonCallbackEntry* removed = nullptr;
    EventSubscription* subscription = nullptr;
    mutex_lock(&callbacks.mutex);
    for (auto& entry : callbacks.entries) {
        if (entry.callback == callback && entry.subscription != nullptr) {
            removed = &entry;
            subscription = entry.subscription;
            entry.subscription = nullptr;
            break;
        }
    }
    mutex_unlock(&callbacks.mutex);
    if (removed == nullptr) {
        return ERROR_NOT_FOUND;
    }
    // Without the mutex, as it waits for a callback that can take it. The entry stays taken until then.
    event_unsubscribe(subscription);
    mutex_lock(&callbacks.mutex);
    *removed = {};
    mutex_unlock(&callbacks.mutex);
    return ERROR_NONE;
}

#pragma GCC diagnostic pop

const DeviceType BUTTON_TYPE {
    .name = "button",
};

}
