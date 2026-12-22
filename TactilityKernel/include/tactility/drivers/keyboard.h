// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>

#include <tactility/device.h>
#include <tactility/error.h>
#include <tactility/event.h>

/**
 * @brief Named Unicode codepoints for KeyboardKeyData::key.
 *
 * Some common codepoints.
 * There are no official codepoints for arrow keys, so we use the symbols as placeholder.
 * Subsystems like LVGL can translate these special codepoints to specific actions.
 */
typedef enum {
    CODEPOINT_ENTER       = 10,
    CODEPOINT_ESCAPE      = '\x1B',
    CODEPOINT_BACKSPACE   = '\b',
    CODEPOINT_DELETE      = '\x7F',
    CODEPOINT_TAB         = '\t',
    CODEPOINT_ARROW_LEFT  = 0x2190,
    CODEPOINT_ARROW_UP    = 0x2191,
    CODEPOINT_ARROW_RIGHT = 0x2192,
    CODEPOINT_ARROW_DOWN  = 0x2193,
    CODEPOINT_HOME        = 0x21F1,
    CODEPOINT_END         = 0x21F2,
    /** Moves the focus to the next widget, for devices that can only step through widgets (e.g. an encoder wheel) */
    CODEPOINT_FOCUS_NEXT     = 0x21E5,
    /** Moves the focus to the previous widget, for devices that can only step through widgets (e.g. an encoder wheel) */
    CODEPOINT_FOCUS_PREVIOUS = 0x21E4,
} CodePoint;

/** @brief KeyboardKeyData::modifiers bit: Ctrl was held */
#define KEYBOARD_MODIFIER_CTRL  (1U << 0)
/** @brief KeyboardKeyData::modifiers bit: Alt was held */
#define KEYBOARD_MODIFIER_ALT   (1U << 1)
/** @brief KeyboardKeyData::modifiers bit: Shift was held */
#define KEYBOARD_MODIFIER_SHIFT (1U << 2)

/**
 * @brief A single key event read from a keyboard device.
 */
struct KeyboardKeyData {
    /**
     * @brief The key. Always a Unicode codepoint - never a raw scan code.
     *
     * For a key that produces a character, this is that character's codepoint (e.g. 'a', ' '). For
     * a key with no character representation, or one of the handful of C0 control keys every
     * driver needs, this is one of the CodePoint enum values above - never an LVGL LV_KEY_*
     * constant directly. See ctrl's doc comment below for the CodePoint values that numerically
     * collide with real C0 control codes.
     */
    uint32_t key;
    /** @brief True if the key was pressed, false if released. */
    bool pressed;
    /**
     * @brief True if another key event is already queued and read_key() should be called again
     * immediately to drain it. False if this was the last pending event.
     */
    bool continue_reading;
    /**
     * @brief True if Ctrl was held when this key was pressed.
     * @deprecated Use `modifiers` with KEYBOARD_MODIFIER_CTRL.
     */
    bool ctrl;
    /**
     * @brief True if Alt was held when this key was pressed.
     * @deprecated Use `modifiers` with KEYBOARD_MODIFIER_ALT.
     */
    bool alt;
    /**
     * @brief Bitset of KEYBOARD_MODIFIER_* values that were held when this key was pressed.
     *
     * Reported separately rather than folded into `key` because the two encodings collide: the C0
     * control codes a terminal expects for Ctrl chords (Ctrl+C is 0x03, Ctrl+K is 0x0B, ...) overlap
     * the four CodePoint values that remain in true C0 range (CODEPOINT_ENTER is Ctrl+J/10,
     * CODEPOINT_BACKSPACE is Ctrl+H/8, CODEPOINT_TAB is Ctrl+I/9, CODEPOINT_ESCAPE is Ctrl+[/27), so
     * a single uint32_t cannot express both. Consumers that want control codes derive them here, e.g.
     * `((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')) ? (key & 0x1F) : key`
     * when KEYBOARD_MODIFIER_CTRL is set.
     *
     * `key` already holds the shifted character, so KEYBOARD_MODIFIER_SHIFT only matters for keys
     * without a shifted character of their own (e.g. Shift+Tab).
     *
     * Drivers leave the bits of modifiers that their hardware cannot report cleared.
     */
    uint8_t modifiers;
    /**
     * @brief Standard USB HID keyboard usage code for this key (USB HID Usage Tables, page 0x07),
     * or 0 if this driver doesn't compute one (most don't - `key` is the only field most consumers need).
     * Populated by drivers whose hardware layout maps cleanly onto HID usage codes, so consumers that
     * want to mirror physical key presses as real HID reports (e.g. USB HID output) don't have to
     * reverse-engineer one out of `key`'s codepoint encoding.
     * Encoding is lossy for keys with no Unicode/LVGL representation at all, e.g. F1-F12.
     */
    uint8_t hid_keycode;
    /**
     * @brief HID modifier bitmask (report byte 0: bit0=LeftCtrl, bit1=LeftShift, bit2=LeftAlt,
     * bit3=LeftGui, bit4-7=Right variants) matching hid_keycode, or 0 if hid_keycode is 0.
     */
    uint8_t hid_modifier;
};

/** A queue depth that suits most subscribers of keyboard_event_channel() */
#define KEYBOARD_EVENT_QUEUE_CAPACITY 4

/**
 * @brief The channel of the keys of all keyboards, with the keyboard device as source and a KeyboardKeyData as data.
 * A held key is emitted once. Keyboards with KeyboardApi::read_key only emit when something reads them, so subscribers
 * that don't rely on others for that use keyboard_poll_event().
 * Callbacks run on the task that reads the keyboard or on the task of the driver, so they must not block.
 */
struct EventChannel* keyboard_event_channel(void);

/**
 * @brief Optional capabilities of the keyboard.
 */
enum KeyboardCapability {
    /**
     * The device can't type arbitrary text (e.g. buttons, an encoder or a trackball).
     * It doesn't count as a hardware keyboard, so the software keyboard stays available.
     */
    KEYBOARD_CAPABILITY_RESTRICTED = 1 << 0
};

/**
 * @brief API for keyboard drivers.
 */
struct KeyboardApi {
    /** Bitset of KeyboardCapability values. */
    uint32_t capabilities;

    /**
     * @brief Reads the next pending key event, if any.
     * May be NULL if the driver instead pushes events itself via keyboard_emit_key() (e.g. from a dedicated interrupt-handling task).
     * @param[in] device the keyboard device
     * @param[out] data the key event data
     * @retval ERROR_NONE when the operation was successful
     */
    error_t (*read_key)(struct Device* device, struct KeyboardKeyData* data);

    /**
     * @brief Returns the backlight if the keyboard has one.
     * @warning Returns a referenced device. Must call device_put() afterwards.
     * @param[in] device the keyboard device
     * @param[out] backlight_device the output backlight device
     * @retval ERROR_NONE when the backlight_device was set
     * @retval ERROR_NOT_SUPPORTED when this device has no backlight
     */
    error_t (*get_backlight)(struct Device* device, struct Device** backlight_device);
};

/**
 * @brief Reads the next pending key event using the specified keyboard device. Also emits it on keyboard_event_channel().
 * @retval ERROR_NONE @a data filled - key == 0 if nothing is pending
 * @retval ERROR_INVALID_STATE @a device isn't currently started (e.g. hotplug-absent)
 * @retval ERROR_NOT_SUPPORTED the driver has no KeyboardApi::read_key (it pushes events via
 * keyboard_emit_key() instead)
 */
error_t keyboard_read_key(struct Device* device, struct KeyboardKeyData* data);

/**
 * @brief Takes the next event from a queue subscription to keyboard_event_channel(). Reads the keyboard when the queue is empty.
 * @param[in] device the keyboard device that @a subscription is for
 * @param[in] subscription the subscription
 * @param[out] out_data the key
 * @retval ERROR_NONE @a out_data was filled
 * @retval ERROR_TIMEOUT there is no event
 */
error_t keyboard_poll_event(struct Device* device, struct EventSubscription* subscription, struct KeyboardKeyData* out_data);

/**
 * @brief For drivers: emits a key event on keyboard_event_channel().
 * For a driver whose hardware delivers key events asynchronously (e.g. from a dedicated
 * interrupt-handling task) rather than on demand - KeyboardApi::read_key may be left NULL when
 * the driver calls this instead.
 * @warning Not ISR-safe (takes a mutex); call from a task, not directly from interrupt context.
 * @param[in] device the keyboard device the event originated from
 * @param[in] data the key event
 */
void keyboard_emit_key(struct Device* device, struct KeyboardKeyData data);

/**
 * @brief Returns the backlight if the keyboard has one.
 * @warning Returns a referenced device. Must call device_put() afterwards.
 * @param[in] device the keyboard device
 * @param[out] backlight_device the output backlight device
 * @retval ERROR_NONE when the backlight_device was set
 * @retval ERROR_NOT_SUPPORTED when this device has no backlight
 */
error_t keyboard_get_backlight(struct Device* device, struct Device** backlight_device);

/**
 * @param[in] device the keyboard device
 * @param[in] capability the bitset of KeyboardCapability value(s) being queried
 * @return true if all specified capabilities are available for this device
 */
bool keyboard_has_capability(struct Device* device, uint32_t capability);

/**
 * @brief Standard USB HID keyboard modifier bits (boot report byte 0), matching the layout
 * documented on KeyboardKeyData::hid_modifier.
 */
typedef enum {
    KEYBOARD_HID_MOD_LEFT_CTRL   = 1 << 0,
    KEYBOARD_HID_MOD_LEFT_SHIFT  = 1 << 1,
    KEYBOARD_HID_MOD_LEFT_ALT    = 1 << 2,
    KEYBOARD_HID_MOD_LEFT_GUI    = 1 << 3,
    KEYBOARD_HID_MOD_RIGHT_CTRL  = 1 << 4,
    KEYBOARD_HID_MOD_RIGHT_SHIFT = 1 << 5,
    KEYBOARD_HID_MOD_RIGHT_ALT   = 1 << 6,
    KEYBOARD_HID_MOD_RIGHT_GUI   = 1 << 7,
} KeyboardHidModifier;

/**
 * @brief Converts a HID modifier byte (KeyboardHidModifier bits) to KEYBOARD_MODIFIER_* bits.
 */
static inline uint8_t keyboard_modifiers_from_hid(uint8_t hid_modifier) {
    uint8_t modifiers = 0;
    if (hid_modifier & (KEYBOARD_HID_MOD_LEFT_CTRL | KEYBOARD_HID_MOD_RIGHT_CTRL)) modifiers |= KEYBOARD_MODIFIER_CTRL;
    if (hid_modifier & (KEYBOARD_HID_MOD_LEFT_ALT | KEYBOARD_HID_MOD_RIGHT_ALT)) modifiers |= KEYBOARD_MODIFIER_ALT;
    if (hid_modifier & (KEYBOARD_HID_MOD_LEFT_SHIFT | KEYBOARD_HID_MOD_RIGHT_SHIFT)) modifiers |= KEYBOARD_MODIFIER_SHIFT;
    return modifiers;
}

/**
 * @brief Maps a USB HID keyboard usage code (HID Usage Tables page 0x07) plus boot-report
 * modifier byte to the Unicode codepoint contract of KeyboardKeyData::key.
 *
 * Shared by every transport that carries standard HID keyboard reports (USB HID host, BLE HID
 * host) so they produce identical key events. A key that produces an ordinary character yields
 * that character's codepoint, shifted/caps-locked as appropriate; keys with no character of
 * their own yield their CodePoint enum value. Ctrl/Alt do not suppress the key - callers that
 * need the chord report the modifiers alongside (see KeyboardKeyData::ctrl).
 *
 * @param[in] hid_modifier boot report byte 0 (KeyboardHidModifier bits)
 * @param[in] hid_keycode usage code, e.g. 0x04 for 'a'
 * @param[in] caps_lock whether Caps Lock is currently active on the keyboard
 * @param[in] num_lock whether Num Lock is currently active on the keyboard
 * @return the codepoint, or 0 when the key has no mapping
 */
uint32_t keyboard_key_from_hid_usage(uint8_t hid_modifier, uint8_t hid_keycode, bool caps_lock, bool num_lock);

/** @deprecated Use event_subscribe_queue() with keyboard_event_channel(). `internal` is for internal use only. */
struct KeyboardEventSubscription {
    struct {
        struct EventSubscription* subscription;
    } internal;
};

/** @deprecated Use event_subscribe_queue() with keyboard_event_channel() */
__attribute__((deprecated("Use event_subscribe_queue() with keyboard_event_channel()")))
error_t keyboard_subscribe(struct Device* device, struct KeyboardEventSubscription* sub);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t keyboard_unsubscribe(struct Device* device, struct KeyboardEventSubscription* sub);

/** @deprecated Use keyboard_poll_event() */
__attribute__((deprecated("Use keyboard_poll_event()")))
error_t keyboard_poll(struct Device* device, struct KeyboardEventSubscription* sub, struct KeyboardKeyData* out_data);

extern const struct DeviceType KEYBOARD_TYPE;

#ifdef __cplusplus
}
#endif
