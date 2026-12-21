// SPDX-License-Identifier: Apache-2.0
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/drivers/gamepad.h>
#include <tactility/error.h>

#include <cstring>

#define GAMEPAD_DRIVER_API(driver) ((struct GamepadApi*)driver->api)

namespace {

struct SubscriptionsMutex {
    Mutex handle {};
    SubscriptionsMutex() { mutex_construct(&handle); }
    ~SubscriptionsMutex() { mutex_destruct(&handle); }
};

// Guards the list and the queues of the subscriptions
SubscriptionsMutex subscriptions_mutex;
GamepadEventSubscription* subscriptions = nullptr;

// Caller must hold subscriptions_mutex
void queue_event(GamepadEventSubscription* sub, const GamepadEvent& event) {
    auto& internal = sub->internal;
    if (internal.overflow) {
        return;
    }
    if (internal.count == GAMEPAD_EVENT_QUEUE_CAPACITY) {
        internal.overflow = true;
        return;
    }
    internal.queue[(internal.head + internal.count) % GAMEPAD_EVENT_QUEUE_CAPACITY] = event;
    internal.count++;
}

} // namespace

extern "C" {

error_t gamepad_get_info(Device* device, GamepadInfo* out_info) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return GAMEPAD_DRIVER_API(driver)->get_info(device, out_info);
}

error_t gamepad_get_state(Device* device, GamepadState* out_state) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return GAMEPAD_DRIVER_API(driver)->get_state(device, out_state);
}

error_t gamepad_set_rumble(Device* device, uint16_t low_frequency, uint16_t high_frequency, uint32_t duration_ms) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    if (GAMEPAD_DRIVER_API(driver)->set_rumble == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return GAMEPAD_DRIVER_API(driver)->set_rumble(device, low_frequency, high_frequency, duration_ms);
}

error_t gamepad_subscribe(Device* device, GamepadEventSubscription* sub, TaskEventGroup* event_group) {
    mutex_lock(&subscriptions_mutex.handle);
    for (auto* current = subscriptions; current != nullptr; current = current->internal.next) {
        if (current == sub) {
            mutex_unlock(&subscriptions_mutex.handle);
            return ERROR_INVALID_STATE;
        }
    }
    uint32_t bit = 0;
    const error_t error = task_event_group_claim_bit(event_group, &bit);
    if (error != ERROR_NONE) {
        mutex_unlock(&subscriptions_mutex.handle);
        return error;
    }
    sub->bit = bit;
    sub->internal = {};
    sub->internal.device = device;
    sub->internal.event_group = event_group;
    sub->internal.next = subscriptions;
    subscriptions = sub;
    mutex_unlock(&subscriptions_mutex.handle);
    return ERROR_NONE;
}

error_t gamepad_unsubscribe(Device* /*device*/, GamepadEventSubscription* sub) {
    error_t result = ERROR_NOT_FOUND;
    mutex_lock(&subscriptions_mutex.handle);
    for (GamepadEventSubscription** link = &subscriptions; *link != nullptr; link = &(*link)->internal.next) {
        if (*link == sub) {
            *link = sub->internal.next;
            task_event_group_release_bit(sub->internal.event_group, sub->bit);
            result = ERROR_NONE;
            break;
        }
    }
    mutex_unlock(&subscriptions_mutex.handle);
    return result;
}

error_t gamepad_poll(GamepadEventSubscription* sub, GamepadEvent* out_event) {
    auto& internal = sub->internal;
    error_t result = ERROR_NONE;
    mutex_lock(&subscriptions_mutex.handle);
    if (internal.count > 0) {
        *out_event = internal.queue[internal.head];
        internal.head = (internal.head + 1) % GAMEPAD_EVENT_QUEUE_CAPACITY;
        internal.count--;
    } else if (internal.overflow) {
        *out_event = { .type = GAMEPAD_EVENT_OVERFLOW, .index = 0, .pressed = false, .direction = 0 };
        internal.overflow = false;
    } else if (internal.axes_pending) {
        *out_event = { .type = GAMEPAD_EVENT_AXES, .index = 0, .pressed = false, .direction = 0 };
        internal.axes_pending = false;
    } else {
        result = ERROR_TIMEOUT;
    }
    mutex_unlock(&subscriptions_mutex.handle);
    return result;
}

void gamepad_publish(Device* device, const GamepadState* previous, const GamepadState* current) {
    const uint32_t changed_buttons = previous->buttons ^ current->buttons;
    const bool axes_changed = memcmp(previous->axes, current->axes, sizeof(current->axes)) != 0;
    bool hats_changed = false;
    for (size_t h = 0; h < GAMEPAD_HAT_MAX; h++) {
        hats_changed |= previous->hats[h] != current->hats[h];
    }
    if (changed_buttons == 0 && !axes_changed && !hats_changed) {
        return;
    }

    mutex_lock(&subscriptions_mutex.handle);
    for (auto* sub = subscriptions; sub != nullptr; sub = sub->internal.next) {
        if (sub->internal.device != device) {
            continue;
        }
        for (uint8_t button = 0; button < GAMEPAD_BUTTON_MAX; button++) {
            if ((changed_buttons & (1UL << button)) != 0) {
                const bool pressed = (current->buttons & (1UL << button)) != 0;
                queue_event(sub, { .type = GAMEPAD_EVENT_BUTTON, .index = button, .pressed = pressed, .direction = 0 });
            }
        }
        for (uint8_t hat = 0; hat < GAMEPAD_HAT_MAX; hat++) {
            if (previous->hats[hat] != current->hats[hat]) {
                queue_event(sub, { .type = GAMEPAD_EVENT_HAT, .index = hat, .pressed = false, .direction = current->hats[hat] });
            }
        }
        sub->internal.axes_pending |= axes_changed;
        task_event_group_signal(sub->internal.event_group, sub->bit);
    }
    mutex_unlock(&subscriptions_mutex.handle);
}

const DeviceType GAMEPAD_TYPE {
    .name = "gamepad"
};

}
