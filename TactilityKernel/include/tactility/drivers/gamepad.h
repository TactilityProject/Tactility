// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include <tactility/device.h>
#include <tactility/error.h>
#include <tactility/event.h>

/**
 * @file gamepad.h
 * @brief Game input devices: gamepads, joysticks, wheels and arcade sticks.
 *
 * Drivers map their controls to one standard layout, so apps work with every gamepad.
 * Buttons are named by their position, not by their label: GAMEPAD_BUTTON_SOUTH is A on an Xbox controller and Cross on a PlayStation controller.
 * The main D-pad is reported as buttons. Further D-pads (e.g. the POV hats of a flight stick) are hats.
 * Controls outside of the standard layout are the buttons from GAMEPAD_BUTTON_EXTRA_1 and the axes from GAMEPAD_AXIS_EXTRA_1.
 *
 * Games read the state of all controls with gamepad_get_state(), e.g. once per frame.
 * Code that waits for input subscribes with gamepad_subscribe(): it gets every press and release, also the ones between two reads.
 * Drivers report each new state with gamepad_publish(), which creates the events.
 */

struct TaskEventGroup;

enum GamepadButton {
    GAMEPAD_BUTTON_SOUTH,
    GAMEPAD_BUTTON_EAST,
    GAMEPAD_BUTTON_WEST,
    GAMEPAD_BUTTON_NORTH,
    /** Select, View or Share */
    GAMEPAD_BUTTON_BACK,
    /** The Xbox, PlayStation or Home button */
    GAMEPAD_BUTTON_GUIDE,
    /** Start, Menu or Options */
    GAMEPAD_BUTTON_START,
    /** Pressing the left stick */
    GAMEPAD_BUTTON_LEFT_STICK,
    /** Pressing the right stick */
    GAMEPAD_BUTTON_RIGHT_STICK,
    GAMEPAD_BUTTON_LEFT_SHOULDER,
    GAMEPAD_BUTTON_RIGHT_SHOULDER,
    GAMEPAD_BUTTON_DPAD_UP,
    GAMEPAD_BUTTON_DPAD_DOWN,
    GAMEPAD_BUTTON_DPAD_LEFT,
    GAMEPAD_BUTTON_DPAD_RIGHT,
    /** The capture button of an Xbox Series controller, or the microphone button of a PlayStation 5 controller */
    GAMEPAD_BUTTON_MISC,
    /** The first button outside of the standard layout, e.g. a paddle. The others follow it. */
    GAMEPAD_BUTTON_EXTRA_1,
};

/** The number of buttons that GamepadState::buttons holds */
#define GAMEPAD_BUTTON_MAX 32

enum GamepadAxis {
    /** -32768 (left) to 32767 (right) */
    GAMEPAD_AXIS_LEFT_X,
    /** -32768 (up) to 32767 (down) */
    GAMEPAD_AXIS_LEFT_Y,
    GAMEPAD_AXIS_RIGHT_X,
    GAMEPAD_AXIS_RIGHT_Y,
    /** 0 (released) to 32767 (fully pressed). A digital trigger is 0 or 32767. */
    GAMEPAD_AXIS_LEFT_TRIGGER,
    GAMEPAD_AXIS_RIGHT_TRIGGER,
    /** The first axis outside of the standard layout, e.g. a throttle. The others follow it. -32768 to 32767. */
    GAMEPAD_AXIS_EXTRA_1,
};

/** The number of axes that GamepadState::axes holds */
#define GAMEPAD_AXIS_MAX 8

/** The number of hats that GamepadState::hats holds */
#define GAMEPAD_HAT_MAX 4

/** Bits of a hat direction. Two bits are set for a diagonal, none when centred. */
#define GAMEPAD_HAT_UP    (1U << 0)
#define GAMEPAD_HAT_DOWN  (1U << 1)
#define GAMEPAD_HAT_LEFT  (1U << 2)
#define GAMEPAD_HAT_RIGHT (1U << 3)

/** The controls a gamepad has */
struct GamepadInfo {
    /** Bit n is set when the gamepad has button n (see GamepadButton) */
    uint32_t buttons;
    /** Bit n is set when the gamepad has axis n (see GamepadAxis) */
    uint8_t axes;
    /** The number of hats, without the main D-pad */
    uint8_t hat_count;
};

struct GamepadState {
    /** Bit n is set while button n is pressed (see GamepadButton) */
    uint32_t buttons;
    /** The values of the axes, see GamepadAxis. 0 for the axes that the gamepad doesn't have. */
    int16_t axes[GAMEPAD_AXIS_MAX];
    /** GAMEPAD_HAT_* bits of each hat */
    uint8_t hats[GAMEPAD_HAT_MAX];
};

enum GamepadEventType {
    /** A button was pressed or released */
    GAMEPAD_EVENT_BUTTON,
    /** A hat changed its direction */
    GAMEPAD_EVENT_HAT,
    /** One or more axes changed. Only from the deprecated gamepad_poll(), see gamepad_axes_event_channel(). */
    GAMEPAD_EVENT_AXES,
    /** Button and hat events were lost. Only from the deprecated gamepad_poll(), see event_take_lost(). */
    GAMEPAD_EVENT_OVERFLOW,
};

struct GamepadEvent {
    enum GamepadEventType type;
    /** The GamepadButton for GAMEPAD_EVENT_BUTTON, the hat for GAMEPAD_EVENT_HAT */
    uint8_t index;
    /** GAMEPAD_EVENT_BUTTON: true when pressed */
    bool pressed;
    /** GAMEPAD_EVENT_HAT: the GAMEPAD_HAT_* bits */
    uint8_t direction;
};

/** The data of an event of gamepad_axes_event_channel() */
struct GamepadAxesEvent {
    /** The values of all axes, indexed by GamepadAxis */
    int16_t axes[GAMEPAD_AXIS_MAX];
};

/** A queue depth that suits most subscribers of gamepad_event_channel() */
#define GAMEPAD_EVENT_QUEUE_CAPACITY 16

/**
 * @brief The channel of the button and hat events of all gamepads, with the gamepad device as source and a GamepadEvent as data.
 * When event_take_lost() reports lost events, read the current state with gamepad_get_state().
 * Callbacks run on the task of the driver, so they must not block or call the gamepad.
 */
struct EventChannel* gamepad_event_channel(void);

/**
 * @brief The channel of the axis changes of all gamepads, with the gamepad device as source and a GamepadAxesEvent as data.
 * Axes change often. Subscribe with a queue depth of 1 to get only the latest values.
 */
struct EventChannel* gamepad_axes_event_channel(void);

struct GamepadApi {
    /**
     * @brief Gets the controls that the gamepad has.
     * @param[in] device the gamepad device
     * @param[out] out_info the controls
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*get_info)(struct Device* device, struct GamepadInfo* out_info);

    /**
     * @brief Gets the current state of all controls.
     * @param[in] device the gamepad device
     * @param[out] out_state the state
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*get_state)(struct Device* device, struct GamepadState* out_state);

    /**
     * @brief Starts rumbling, or stops it when both magnitudes are 0. NULL when the gamepad can't rumble.
     * @param[in] device the gamepad device
     * @param[in] low_frequency the magnitude of the low frequency (left, heavy) motor, 0 to 65535
     * @param[in] high_frequency the magnitude of the high frequency (right, light) motor, 0 to 65535
     * @param[in] duration_ms how long it rumbles
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*set_rumble)(struct Device* device, uint16_t low_frequency, uint16_t high_frequency, uint32_t duration_ms);
};

/**
 * @brief Gets the controls that the gamepad has.
 */
error_t gamepad_get_info(struct Device* device, struct GamepadInfo* out_info);

/**
 * @brief Gets the current state of all controls of the gamepad.
 */
error_t gamepad_get_state(struct Device* device, struct GamepadState* out_state);

/**
 * @brief Starts rumbling, or stops it when both magnitudes are 0.
 * @retval ERROR_NOT_SUPPORTED when the gamepad can't rumble
 */
error_t gamepad_set_rumble(struct Device* device, uint16_t low_frequency, uint16_t high_frequency, uint32_t duration_ms);

/**
 * @brief For drivers: emits the events of the changes from @a previous to @a current.
 * Call it after each change of the state, on one task at a time per device.
 */
void gamepad_publish(struct Device* device, const struct GamepadState* previous, const struct GamepadState* current);

/**
 * @return true when the button is pressed in @a state
 */
static inline bool gamepad_state_is_pressed(const struct GamepadState* state, enum GamepadButton button) {
    return (unsigned)button < GAMEPAD_BUTTON_MAX && (state->buttons & (1UL << (unsigned)button)) != 0;
}

/**
 * @deprecated Use event_subscribe_queue() with gamepad_event_channel() and gamepad_axes_event_channel().
 * Fields other than `bit` are for internal use only.
 */
struct GamepadEventSubscription {
    /** The bits of the event group that an event signals */
    uint32_t bit;

    struct {
        struct EventSubscription* subscription;
        struct EventSubscription* axes_subscription;
    } internal;
};

/** @deprecated Use event_subscribe_queue() with gamepad_event_channel() */
__attribute__((deprecated("Use event_subscribe_queue() with gamepad_event_channel()")))
error_t gamepad_subscribe(struct Device* device, struct GamepadEventSubscription* sub, struct TaskEventGroup* event_group);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t gamepad_unsubscribe(struct Device* device, struct GamepadEventSubscription* sub);

/**
 * @deprecated Use event_poll()
 * Returns button and hat events first, then GAMEPAD_EVENT_OVERFLOW when events were lost, then GAMEPAD_EVENT_AXES.
 */
__attribute__((deprecated("Use event_poll()")))
error_t gamepad_poll(struct GamepadEventSubscription* sub, struct GamepadEvent* out_event);

extern const struct DeviceType GAMEPAD_TYPE;

#ifdef __cplusplus
}
#endif
