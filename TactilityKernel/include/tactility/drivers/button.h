// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <tactility/device.h>
#include <tactility/drivers/input_codes.h>
#include <tactility/error.h>
#include <tactility/event.h>

enum ButtonValue {
    BUTTON_VALUE_RELEASED = 0,
    BUTTON_VALUE_PRESSED = 1,
};

/**
 * @brief An action emitted by a button device.
 * A button reports key codes (see input_codes.h) with a press or release value, like a Linux EV_KEY event.
 */
struct ButtonEvent {
    uint16_t code;
    enum ButtonValue value;
    /** Milliseconds since boot, see get_millis() */
    uint32_t timestamp_ms;
};

/** A queue depth that suits most subscribers of button_event_channel() */
#define BUTTON_EVENT_QUEUE_CAPACITY 8

/**
 * @brief The channel of the events of all buttons, with the button device as source and a ButtonEvent as data.
 * Callbacks run on the task that emits the event (the timer daemon for gpio-button), so they must not block.
 */
struct EventChannel* button_event_channel(void);

/**
 * @brief API for button drivers.
 */
struct ButtonApi {
    /**
     * @brief Reads the debounced physical state.
     * @param[in] device the button device
     * @param[out] pressed true when the button is held down
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*is_pressed)(struct Device* device, bool* pressed);
};

/**
 * @brief For drivers: emits an event.
 * @warning Not for interrupt handlers.
 * @param[in] device the button device
 * @param[in] event the event
 */
void button_emit_event(struct Device* device, struct ButtonEvent event);

/**
 * @brief Reads the debounced physical state.
 * @retval ERROR_NONE when @a pressed was set
 * @retval ERROR_NOT_SUPPORTED when the driver has no ButtonApi::is_pressed
 */
error_t button_is_pressed(struct Device* device, bool* pressed);

/** @deprecated Use event_subscribe_queue() with button_event_channel(). `internal` is for internal use only. */
struct ButtonEventSubscription {
    struct {
        struct EventSubscription* subscription;
    } internal;
};

/** @deprecated Use event_subscribe_queue() with button_event_channel() */
__attribute__((deprecated("Use event_subscribe_queue() with button_event_channel()")))
error_t button_subscribe(struct Device* device, struct ButtonEventSubscription* sub);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t button_unsubscribe(struct Device* device, struct ButtonEventSubscription* sub);

/** @deprecated Use event_poll() */
__attribute__((deprecated("Use event_poll()")))
error_t button_poll(struct Device* device, struct ButtonEventSubscription* sub, struct ButtonEvent* out_event);

/** Number of callbacks that can be registered with button_callback_add() */
#define BUTTON_CALLBACK_CAPACITY 4

/** The callback of button_callback_add(). The event is only valid during the call. */
typedef void (*button_event_callback_t)(struct Device* device, const struct ButtonEvent* event, void* context);

/**
 * @deprecated Use event_subscribe_callback() with button_event_channel()
 * @retval ERROR_RESOURCE when BUTTON_CALLBACK_CAPACITY callbacks are registered
 */
__attribute__((deprecated("Use event_subscribe_callback() with button_event_channel()")))
error_t button_callback_add(button_event_callback_t callback, void* context);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t button_callback_remove(button_event_callback_t callback);

extern const struct DeviceType BUTTON_TYPE;

#ifdef __cplusplus
}
#endif
