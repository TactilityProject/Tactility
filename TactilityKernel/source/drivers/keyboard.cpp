// SPDX-License-Identifier: Apache-2.0
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/device_event.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/error.h>
#include <tactility/legacy_event_subscription.hpp>

#include <tactility/concurrent/mutex.h>
#include <tactility/std/vector.hpp>

#include <algorithm>
#include <utility>

#define KEYBOARD_DRIVER_API(driver) ((struct KeyboardApi*)driver->api)

// USB HID Usage Tables (page 0x07) key codes used by keyboard_key_from_hid_usage(). Values
// match the HID_KEY_* constants in Espressif's usb/hid_usage_keyboard.h.
enum {
    HID_KEYCODE_ENTER         = 0x28,
    HID_KEYCODE_ESC           = 0x29,
    HID_KEYCODE_BACKSPACE     = 0x2A,
    HID_KEYCODE_TAB           = 0x2B,
    HID_KEYCODE_HOME          = 0x4A,
    HID_KEYCODE_DELETE        = 0x4C,
    HID_KEYCODE_END           = 0x4D,
    HID_KEYCODE_RIGHT         = 0x4F,
    HID_KEYCODE_LEFT          = 0x50,
    HID_KEYCODE_DOWN          = 0x51,
    HID_KEYCODE_UP            = 0x52,
    HID_KEYCODE_KEYPAD_DIV    = 0x54,
    HID_KEYCODE_KEYPAD_MUL    = 0x55,
    HID_KEYCODE_KEYPAD_SUB    = 0x56,
    HID_KEYCODE_KEYPAD_ADD    = 0x57,
    HID_KEYCODE_KEYPAD_ENTER  = 0x58,
    HID_KEYCODE_KEYPAD_1      = 0x59,
    HID_KEYCODE_KEYPAD_2      = 0x5A,
    HID_KEYCODE_KEYPAD_3      = 0x5B,
    HID_KEYCODE_KEYPAD_4      = 0x5C,
    HID_KEYCODE_KEYPAD_5      = 0x5D,
    HID_KEYCODE_KEYPAD_6      = 0x5E,
    HID_KEYCODE_KEYPAD_7      = 0x5F,
    HID_KEYCODE_KEYPAD_8      = 0x60,
    HID_KEYCODE_KEYPAD_9      = 0x61,
    HID_KEYCODE_KEYPAD_0      = 0x62,
    HID_KEYCODE_KEYPAD_DELETE = 0x63,
};

// Unshifted/shifted ASCII for usage codes 0x00-0x38, in usage-code order.
static const uint8_t hid_keycode_to_ascii[57][2] = {
    {0, 0}, {0, 0}, {0, 0}, {0, 0},
    {'a', 'A'}, {'b', 'B'}, {'c', 'C'}, {'d', 'D'}, {'e', 'E'},
    {'f', 'F'}, {'g', 'G'}, {'h', 'H'}, {'i', 'I'}, {'j', 'J'},
    {'k', 'K'}, {'l', 'L'}, {'m', 'M'}, {'n', 'N'}, {'o', 'O'},
    {'p', 'P'}, {'q', 'Q'}, {'r', 'R'}, {'s', 'S'}, {'t', 'T'},
    {'u', 'U'}, {'v', 'V'}, {'w', 'W'}, {'x', 'X'}, {'y', 'Y'},
    {'z', 'Z'},
    {'1', '!'}, {'2', '@'}, {'3', '#'}, {'4', '$'}, {'5', '%'},
    {'6', '^'}, {'7', '&'}, {'8', '*'}, {'9', '('}, {'0', ')'},
    {'\n', '\n'}, {0, 0}, {'\b', 0}, {'\t', '\t'}, {' ', ' '},
    {'-', '_'}, {'=', '+'}, {'[', '{'}, {']', '}'},
    {'\\', '|'}, {'\\', '|'}, {';', ':'}, {'\'', '"'},
    {'`', '~'}, {',', '<'}, {'.', '>'}, {'/', '?'},
};

static EventChannel event_channel = { .name = "keyboard", .max_size = sizeof(KeyboardKeyData), .internal = nullptr };

struct HeldKeysMutex {
    Mutex handle {};
    HeldKeysMutex() { mutex_construct(&handle); }
    ~HeldKeysMutex() { mutex_destruct(&handle); }
};

static HeldKeysMutex held_keys_mutex;

// The key that each keyboard reports as held, so subscribers get its press once. Guarded by held_keys_mutex.
static tt::std::vector<::std::pair<Device*, uint32_t>> held_keys;

static EventSubscription* device_subscription = nullptr;

// Caller must hold held_keys_mutex.
static void forget_held_key(Device* device) {
    ::std::erase_if(held_keys, [device](const auto& held) { return held.first == device; });
}

// A driver forgets its held key when it stops, so a press after a restart is a new press
static void on_device_event(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (event == DEVICE_EVENT_STOPPED || event == DEVICE_EVENT_REMOVED) {
        mutex_lock(&held_keys_mutex.handle);
        forget_held_key(device);
        mutex_unlock(&held_keys_mutex.handle);
    }
}

// Caller must hold held_keys_mutex.
static bool is_held_report(Device* device, const KeyboardKeyData& data) {
    auto entry = ::std::ranges::find_if(held_keys, [device](const auto& held) { return held.first == device; });
    const bool repeated = entry != held_keys.end() && data.pressed && entry->second == data.key;
    if (entry != held_keys.end()) {
        held_keys.erase(entry);
    }
    if (data.pressed && data.key != 0) {
        // Tried again with the next key when it fails
        if (device_subscription == nullptr) {
            event_subscribe_callback(device_event_channel(), nullptr, on_device_event, nullptr, &device_subscription);
        }
        held_keys.emplace_back(device, data.key);
    }
    return repeated;
}

extern "C" {

EventChannel* keyboard_event_channel(void) {
    return &event_channel;
}

uint32_t keyboard_key_from_hid_usage(uint8_t hid_modifier, uint8_t hid_keycode,
                                     bool caps_lock, bool num_lock) {
    bool shift = (hid_modifier & KEYBOARD_HID_MOD_LEFT_SHIFT) || (hid_modifier & KEYBOARD_HID_MOD_RIGHT_SHIFT);

    switch (hid_keycode) {
        case HID_KEYCODE_ENTER:         return CODEPOINT_ENTER;
        case HID_KEYCODE_ESC:           return CODEPOINT_ESCAPE;
        case HID_KEYCODE_BACKSPACE:     return CODEPOINT_BACKSPACE;
        case HID_KEYCODE_DELETE:        return CODEPOINT_DELETE;
        case HID_KEYCODE_TAB:           return CODEPOINT_TAB;
        case HID_KEYCODE_UP:            return CODEPOINT_ARROW_UP;
        case HID_KEYCODE_DOWN:          return CODEPOINT_ARROW_DOWN;
        case HID_KEYCODE_LEFT:          return CODEPOINT_ARROW_LEFT;
        case HID_KEYCODE_RIGHT:         return CODEPOINT_ARROW_RIGHT;
        case HID_KEYCODE_HOME:          return CODEPOINT_HOME;
        case HID_KEYCODE_END:           return CODEPOINT_END;
        case HID_KEYCODE_KEYPAD_ENTER:  return CODEPOINT_ENTER;
        case HID_KEYCODE_KEYPAD_ADD:    return '+';
        case HID_KEYCODE_KEYPAD_SUB:    return '-';
        case HID_KEYCODE_KEYPAD_MUL:    return '*';
        case HID_KEYCODE_KEYPAD_DIV:    return '/';
        case HID_KEYCODE_KEYPAD_0:      return num_lock ? (uint32_t)'0' : 0u;
        case HID_KEYCODE_KEYPAD_1:      return num_lock ? (uint32_t)'1' : (uint32_t)CODEPOINT_END;
        case HID_KEYCODE_KEYPAD_2:      return num_lock ? (uint32_t)'2' : (uint32_t)CODEPOINT_ARROW_DOWN;
        case HID_KEYCODE_KEYPAD_3:      return num_lock ? (uint32_t)'3' : 0u;
        case HID_KEYCODE_KEYPAD_4:      return num_lock ? (uint32_t)'4' : (uint32_t)CODEPOINT_ARROW_LEFT;
        case HID_KEYCODE_KEYPAD_5:      return num_lock ? (uint32_t)'5' : 0u;
        case HID_KEYCODE_KEYPAD_6:      return num_lock ? (uint32_t)'6' : (uint32_t)CODEPOINT_ARROW_RIGHT;
        case HID_KEYCODE_KEYPAD_7:      return num_lock ? (uint32_t)'7' : (uint32_t)CODEPOINT_HOME;
        case HID_KEYCODE_KEYPAD_8:      return num_lock ? (uint32_t)'8' : (uint32_t)CODEPOINT_ARROW_UP;
        case HID_KEYCODE_KEYPAD_9:      return num_lock ? (uint32_t)'9' : 0u;
        case HID_KEYCODE_KEYPAD_DELETE: return num_lock ? (uint32_t)'.' : (uint32_t)CODEPOINT_DELETE;
        default: break;
    }

    // Ctrl and Alt do not suppress the key: the modifiers are reported alongside it in
    // KeyboardKeyData (ctrl/alt), so the plain character still comes through and a consumer
    // that wants a control code derives it. See KeyboardKeyData::ctrl's doc comment.
    if (hid_keycode < (sizeof(hid_keycode_to_ascii) / sizeof(hid_keycode_to_ascii[0]))) {
        bool is_letter = (hid_keycode >= 0x04 && hid_keycode <= 0x1D);
        bool effective_shift = is_letter ? (shift ^ caps_lock) : shift;
        uint8_t ch = hid_keycode_to_ascii[hid_keycode][effective_shift ? 1 : 0];
        if (ch != 0) return (uint32_t)ch;
    }
    return 0;
}

error_t keyboard_read_key(Device* device, KeyboardKeyData* data) {
    // Under the hotplug poller a keyboard device can be constructed but not started (probe
    // hasn't confirmed presence, or it's since detached) - a sync caller like LVGL's indev still
    // polls it every tick regardless, so bail out rather than touching the driver's (possibly
    // unallocated) state.
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) {
        *data = {};
        mutex_lock(&held_keys_mutex.handle);
        forget_held_key(device);
        mutex_unlock(&held_keys_mutex.handle);
        return call.error;
    }

    const auto* driver = device_get_driver(device);

    if (KEYBOARD_DRIVER_API(driver)->read_key == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    // Defaulted here, not per-driver: only drivers whose hardware reports them set them.
    data->ctrl = false;
    data->alt = false;
    data->modifiers = 0;
    data->hid_keycode = 0;
    data->hid_modifier = 0;

    error_t result = KEYBOARD_DRIVER_API(driver)->read_key(device, data);
    if (result == ERROR_NONE) {
        // A sync caller (e.g. LVGL) isn't the only consumer of this key. Drivers report a held key on every read, subscribers only get its press.
        mutex_lock(&held_keys_mutex.handle);
        const bool held = is_held_report(device, *data);
        mutex_unlock(&held_keys_mutex.handle);
        if (!held && data->key != 0) {
            keyboard_emit_key(device, *data);
        }
    } else {
        // The caller releases the key on the error, so its next press is a new press
        mutex_lock(&held_keys_mutex.handle);
        forget_held_key(device);
        mutex_unlock(&held_keys_mutex.handle);
    }
    return result;
}

void keyboard_emit_key(Device* device, KeyboardKeyData data) {
    event_emit(&event_channel, device, &data, sizeof(data));
}

error_t keyboard_get_backlight(Device* device, Device** backlight_device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);

    if (KEYBOARD_DRIVER_API(driver)->get_backlight == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    return KEYBOARD_DRIVER_API(driver)->get_backlight(device, backlight_device);
}

bool keyboard_has_capability(Device* device, uint32_t capability) {
    const auto* driver = device_get_driver(device);
    return (KEYBOARD_DRIVER_API(driver)->capabilities & capability) == capability;
}

error_t keyboard_poll_event(Device* device, EventSubscription* subscription, KeyboardKeyData* out_data) {
    if (event_poll(subscription, nullptr, out_data, sizeof(*out_data), nullptr) == ERROR_NONE) {
        return ERROR_NONE;
    }
    // Emits the key, also to this subscription
    KeyboardKeyData data;
    if (keyboard_read_key(device, &data) != ERROR_NONE || data.key == 0) {
        return ERROR_TIMEOUT;
    }
    return event_poll(subscription, nullptr, out_data, sizeof(*out_data), nullptr);
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

error_t keyboard_subscribe(Device* device, KeyboardEventSubscription* sub) {
    return legacy_event_subscribe(sub, &event_channel, device, nullptr, KEYBOARD_EVENT_QUEUE_CAPACITY);
}

error_t keyboard_unsubscribe(Device*, KeyboardEventSubscription* sub) {
    return legacy_event_unsubscribe(sub, &event_channel);
}

error_t keyboard_poll(Device* device, KeyboardEventSubscription* sub, KeyboardKeyData* out_data) {
    if (sub->internal.subscription == nullptr) {
        return ERROR_TIMEOUT;
    }
    return keyboard_poll_event(device, sub->internal.subscription, out_data);
}

#pragma GCC diagnostic pop

const DeviceType KEYBOARD_TYPE {
    .name = "keyboard",
};

}
