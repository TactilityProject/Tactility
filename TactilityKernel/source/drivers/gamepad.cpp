// SPDX-License-Identifier: Apache-2.0
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/drivers/gamepad.h>
#include <tactility/error.h>
#include <tactility/legacy_event_subscription.hpp>

#include <cstring>

#define GAMEPAD_DRIVER_API(driver) ((struct GamepadApi*)driver->api)

static EventChannel event_channel = { .name = "gamepad", .max_size = sizeof(GamepadEvent), .internal = nullptr };
static EventChannel axes_event_channel = { .name = "gamepad_axes", .max_size = sizeof(GamepadAxesEvent), .internal = nullptr };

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

EventChannel* gamepad_event_channel(void) {
    return &event_channel;
}

EventChannel* gamepad_axes_event_channel(void) {
    return &axes_event_channel;
}

void gamepad_publish(Device* device, const GamepadState* previous, const GamepadState* current) {
    const uint32_t changed_buttons = previous->buttons ^ current->buttons;
    for (uint8_t button = 0; button < GAMEPAD_BUTTON_MAX; button++) {
        if ((changed_buttons & (1UL << button)) != 0) {
            const bool pressed = (current->buttons & (1UL << button)) != 0;
            const GamepadEvent event { .type = GAMEPAD_EVENT_BUTTON, .index = button, .pressed = pressed, .direction = 0 };
            event_emit(&event_channel, device, &event, sizeof(event));
        }
    }
    for (uint8_t hat = 0; hat < GAMEPAD_HAT_MAX; hat++) {
        if (previous->hats[hat] != current->hats[hat]) {
            const GamepadEvent event { .type = GAMEPAD_EVENT_HAT, .index = hat, .pressed = false, .direction = current->hats[hat] };
            event_emit(&event_channel, device, &event, sizeof(event));
        }
    }
    if (memcmp(previous->axes, current->axes, sizeof(current->axes)) != 0) {
        GamepadAxesEvent event;
        memcpy(event.axes, current->axes, sizeof(event.axes));
        event_emit(&axes_event_channel, device, &event, sizeof(event));
    }
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

error_t gamepad_subscribe(Device* device, GamepadEventSubscription* sub, TaskEventGroup* event_group) {
    error_t error = legacy_event_subscribe(sub, &event_channel, device, event_group, GAMEPAD_EVENT_QUEUE_CAPACITY);
    if (error != ERROR_NONE) {
        return error;
    }
    error = event_subscribe_queue(&axes_event_channel, device, event_group, 1, &sub->internal.axes_subscription);
    if (error != ERROR_NONE) {
        legacy_event_unsubscribe(sub, &event_channel);
        return error;
    }
    sub->bit |= event_subscription_get_bit(sub->internal.axes_subscription);
    return ERROR_NONE;
}

error_t gamepad_unsubscribe(Device* /*device*/, GamepadEventSubscription* sub) {
    const error_t error = legacy_event_unsubscribe(sub, &event_channel);
    if (error == ERROR_NONE) {
        event_unsubscribe(sub->internal.axes_subscription);
    }
    return error;
}

error_t gamepad_poll(GamepadEventSubscription* sub, GamepadEvent* out_event) {
    if (sub->internal.subscription == nullptr) {
        return ERROR_TIMEOUT;
    }
    if (legacy_event_poll(sub, out_event) == ERROR_NONE) {
        return ERROR_NONE;
    }
    if (event_take_lost(sub->internal.subscription)) {
        *out_event = { .type = GAMEPAD_EVENT_OVERFLOW, .index = 0, .pressed = false, .direction = 0 };
        return ERROR_NONE;
    }
    GamepadAxesEvent axes;
    if (event_poll(sub->internal.axes_subscription, nullptr, &axes, sizeof(axes), nullptr) == ERROR_NONE) {
        *out_event = { .type = GAMEPAD_EVENT_AXES, .index = 0, .pressed = false, .direction = 0 };
        return ERROR_NONE;
    }
    return ERROR_TIMEOUT;
}

#pragma GCC diagnostic pop

const DeviceType GAMEPAD_TYPE {
    .name = "gamepad"
};

}
