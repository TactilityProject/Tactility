// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/hid.h>
#include <tactility/drivers/hid_internal.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gamepad.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/mouse.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>

#define TAG "hid_generic"

namespace {

constexpr size_t MAX_FIELDS = 64;
constexpr size_t MAX_KEYS = 16;
constexpr size_t MAX_CONSUMER_USAGES = 8;
constexpr size_t KEY_QUEUE_SIZE = 16;
constexpr size_t LED_REPORT_MAX = 8;
constexpr uint8_t MOUSE_BUTTON_COUNT = 3;
constexpr size_t NAME_SIZE = 32;
constexpr size_t REPORT_ID_COUNT = 256;
// Buttons beyond this usage don't fit in GamepadState::buttons
constexpr uint16_t GAMEPAD_BUTTON_USAGE_MAX = 32;
constexpr int16_t GAMEPAD_STICK_MIN = -32768;
constexpr int16_t GAMEPAD_AXIS_VALUE_MAX = 32767;

constexpr uint16_t KEY_ERROR_UNDEFINED = 0x03;
constexpr uint16_t KEY_CAPS_LOCK = 0x39;
constexpr uint16_t KEY_SCROLL_LOCK = 0x47;
constexpr uint16_t KEY_NUM_LOCK = 0x53;
constexpr uint16_t KEY_LEFT_CTRL = 0xE0;
constexpr uint16_t KEY_RIGHT_GUI = 0xE7;

constexpr uint16_t LED_NUM_LOCK = 0x01;
constexpr uint16_t LED_CAPS_LOCK = 0x02;
constexpr uint16_t LED_SCROLL_LOCK = 0x03;

// Used when the transport has no report descriptor, which is what boot protocol keyboards send
constexpr uint8_t BOOT_KEYBOARD_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};

struct GenericHid {
    Device* hid = nullptr;
    HidField fields[MAX_FIELDS] = {};
    size_t field_count = 0;
    // The output report of the keyboard LEDs
    bool has_led_report = false;
    uint8_t led_report_id = 0;
    size_t led_report_length = 0;

    Device keyboard = {};
    char keyboard_name[NAME_SIZE] = {};
    bool keyboard_added = false;
    Mutex key_mutex = {};
    KeyboardKeyData key_queue[KEY_QUEUE_SIZE] = {};
    uint8_t key_head = 0;
    uint8_t key_count = 0;
    // Keys and modifiers are held per report id, as a device can send them in different reports
    uint16_t pressed_usages[MAX_KEYS] = {};
    // The key published on press, so the release reports the same key when Shift changed in between
    uint32_t pressed_keys[MAX_KEYS] = {};
    uint8_t pressed_report_ids[MAX_KEYS] = {};
    size_t pressed_count = 0;
    uint8_t modifiers[REPORT_ID_COUNT] = {};
    bool caps_lock = false;
    bool num_lock = true;
    bool scroll_lock = false;

    Device mouse = {};
    char mouse_name[NAME_SIZE] = {};
    bool mouse_added = false;
    std::atomic<int32_t> mouse_dx {0};
    std::atomic<int32_t> mouse_dy {0};
    std::atomic<int32_t> mouse_wheel {0};
    std::atomic<uint8_t> mouse_buttons {0};
    bool mouse_has_wheel = false;
    uint8_t mouse_buttons_by_report[REPORT_ID_COUNT] = {};

    Device gamepad = {};
    char gamepad_name[NAME_SIZE] = {};
    bool gamepad_added = false;
    Mutex gamepad_mutex = {};
    GamepadState gamepad_state = {};
    GamepadInfo gamepad_info = {};
    // What each button usage of the Button page controls, see GamepadControl
    int8_t gamepad_buttons[GAMEPAD_BUTTON_USAGE_MAX + 1] = {};
    // The axis of the Generic Desktop usages X to Dial, or -1
    int8_t gamepad_desktop_axes[HID_USAGE_GENERIC_DESKTOP_DIAL - HID_USAGE_GENERIC_DESKTOP_X + 1] = {};
    int8_t gamepad_accelerator_axis = -1;
    int8_t gamepad_brake_axis = -1;
    // The hat switches: the field, the value of the field that holds the hat, and GAMEPAD_CONTROL_DPAD or the hat
    struct {
        uint16_t field;
        uint16_t element;
        int8_t control;
    } gamepad_hats[GAMEPAD_HAT_MAX + 1] = {};
    size_t gamepad_hat_count = 0;

    uint16_t consumer_usages[MAX_CONSUMER_USAGES] = {};
    uint8_t consumer_report_ids[MAX_CONSUMER_USAGES] = {};
    size_t consumer_count = 0;
};

GenericHid* get_context(Device* device) {
    return static_cast<GenericHid*>(device_get_driver_data(device));
}

bool is_keyboard_application(uint32_t application) {
    return application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_KEYBOARD) ||
        application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_KEYPAD);
}

bool is_mouse_application(uint32_t application) {
    return application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_MOUSE) ||
        application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_POINTER);
}

bool is_gamepad_application(uint32_t application) {
    return application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_JOYSTICK) ||
        application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_GAMEPAD) ||
        application == HID_USAGE_ID(HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_MULTI_AXIS_CONTROLLER);
}

bool is_keyboard_field(const HidField& field) {
    return field.type == HID_REPORT_INPUT && is_keyboard_application(field.application) && field.usage_page == HID_PAGE_KEYBOARD;
}

bool is_mouse_field(const HidField& field) {
    if (field.type != HID_REPORT_INPUT || !is_mouse_application(field.application)) {
        return false;
    }
    return field.usage_page == HID_PAGE_BUTTON || field.usage_page == HID_PAGE_GENERIC_DESKTOP;
}

bool is_gamepad_field(const HidField& field) {
    if (field.type != HID_REPORT_INPUT || !is_gamepad_application(field.application)) {
        return false;
    }
    return field.usage_page == HID_PAGE_BUTTON || field.usage_page == HID_PAGE_GENERIC_DESKTOP || field.usage_page == HID_PAGE_SIMULATION;
}

bool is_consumer_field(const HidField& field) {
    return field.type == HID_REPORT_INPUT && field.usage_page == HID_PAGE_CONSUMER &&
        (field.application >> 16) == HID_PAGE_CONSUMER;
}

// region Keyboard

void push_key(GenericHid& context, uint32_t key, bool pressed, uint16_t usage, uint8_t modifier) {
    KeyboardKeyData data = {};
    data.key = key;
    data.pressed = pressed;
    data.modifiers = keyboard_modifiers_from_hid(modifier);
    data.ctrl = (data.modifiers & KEYBOARD_MODIFIER_CTRL) != 0;
    data.alt = (data.modifiers & KEYBOARD_MODIFIER_ALT) != 0;
    data.hid_keycode = static_cast<uint8_t>(usage);
    data.hid_modifier = modifier;

    mutex_lock(&context.key_mutex);
    if (context.key_count < KEY_QUEUE_SIZE) {
        context.key_queue[(context.key_head + context.key_count) % KEY_QUEUE_SIZE] = data;
        context.key_count++;
    }
    mutex_unlock(&context.key_mutex);
}

void send_leds(GenericHid& context) {
    // A report that doesn't fit isn't sent truncated
    if (!context.has_led_report || context.led_report_length > LED_REPORT_MAX) {
        return;
    }
    uint8_t report[LED_REPORT_MAX] = {};
    for (size_t j = 0; j < context.field_count; j++) {
        const auto& led = context.fields[j];
        if (led.type != HID_REPORT_OUTPUT || led.report_id != context.led_report_id || led.usage_page != HID_PAGE_LED || led.bit_size != 1) {
            continue;
        }
        for (uint16_t k = 0; k < led.count; k++) {
            const uint32_t bit = led.bit_offset + k;
            if (bit / 8 >= context.led_report_length) {
                break;
            }
            const uint16_t usage = hid_field_get_usage(&led, k, 0);
            const bool on = (usage == LED_NUM_LOCK && context.num_lock) ||
                (usage == LED_CAPS_LOCK && context.caps_lock) ||
                (usage == LED_SCROLL_LOCK && context.scroll_lock);
            if (on) {
                report[bit / 8] |= 1 << (bit % 8);
            }
        }
    }
    hid_send_report(context.hid, HID_REPORT_OUTPUT, context.led_report_id, report, context.led_report_length);
}

/** @return true when the key toggles a lock instead of typing */
bool handle_lock_key(GenericHid& context, uint16_t usage) {
    switch (usage) {
        case KEY_CAPS_LOCK: context.caps_lock = !context.caps_lock; break;
        case KEY_NUM_LOCK: context.num_lock = !context.num_lock; break;
        case KEY_SCROLL_LOCK: context.scroll_lock = !context.scroll_lock; break;
        default: return false;
    }
    send_leds(context);
    return true;
}

void handle_keyboard_report(GenericHid& context, uint8_t report_id, const uint8_t* data, size_t length) {
    uint8_t modifier = 0;
    uint16_t usages[MAX_KEYS] = {};
    size_t usage_count = 0;
    bool has_keyboard_fields = false;

    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (field.report_id != report_id || !is_keyboard_field(field)) {
            continue;
        }
        has_keyboard_fields = true;
        for (uint16_t k = 0; k < field.count; k++) {
            const int32_t value = hid_field_get_value(&field, data, length, k);
            const bool variable = (field.flags & HID_FIELD_FLAG_VARIABLE) != 0;
            if (variable && value == 0) {
                continue;
            }
            const uint16_t usage = hid_field_get_usage(&field, k, value);
            if (usage >= KEY_LEFT_CTRL && usage <= KEY_RIGHT_GUI) {
                modifier |= 1 << (usage - KEY_LEFT_CTRL);
            } else if (usage > KEY_ERROR_UNDEFINED && usage_count < MAX_KEYS) {
                usages[usage_count++] = usage;
            }
        }
    }
    if (!has_keyboard_fields || !context.keyboard_added) {
        return;
    }
    context.modifiers[report_id] = modifier;
    modifier = 0;
    for (uint8_t report_modifier : context.modifiers) {
        modifier |= report_modifier;
    }

    // Releases of the keys of this report
    for (size_t i = 0; i < context.pressed_count; i++) {
        if (context.pressed_report_ids[i] != report_id) {
            continue;
        }
        bool still_pressed = false;
        for (size_t j = 0; j < usage_count; j++) {
            if (usages[j] == context.pressed_usages[i]) {
                still_pressed = true;
                break;
            }
        }
        if (!still_pressed && context.pressed_keys[i] != 0) {
            push_key(context, context.pressed_keys[i], false, context.pressed_usages[i], modifier);
        }
    }

    // Only the keys that fit in the pressed list are pressed, so each press gets a release
    size_t room = MAX_KEYS;
    for (size_t i = 0; i < context.pressed_count; i++) {
        if (context.pressed_report_ids[i] != report_id) {
            room--;
        }
    }
    uint32_t keys[MAX_KEYS] = {};
    bool held[MAX_KEYS] = {};
    bool kept[MAX_KEYS] = {};
    // Held keys keep their place first
    for (size_t i = 0; i < usage_count; i++) {
        for (size_t j = 0; j < context.pressed_count; j++) {
            if (context.pressed_report_ids[j] == report_id && context.pressed_usages[j] == usages[i]) {
                keys[i] = context.pressed_keys[j];
                held[i] = true;
                break;
            }
        }
        if (!held[i]) {
            continue;
        }
        if (room > 0) {
            kept[i] = true;
            room--;
        } else if (keys[i] != 0) {
            push_key(context, keys[i], false, usages[i], modifier);
        }
    }
    // Presses
    for (size_t i = 0; i < usage_count; i++) {
        if (held[i] || room == 0) {
            continue;
        }
        kept[i] = true;
        room--;
        if (handle_lock_key(context, usages[i])) {
            continue;
        }
        keys[i] = keyboard_key_from_hid_usage(modifier, static_cast<uint8_t>(usages[i]), context.caps_lock, context.num_lock);
        if (keys[i] != 0) {
            push_key(context, keys[i], true, usages[i], modifier);
        }
    }

    // The keys of other reports stay held
    size_t count = 0;
    for (size_t i = 0; i < context.pressed_count; i++) {
        if (context.pressed_report_ids[i] != report_id) {
            context.pressed_usages[count] = context.pressed_usages[i];
            context.pressed_keys[count] = context.pressed_keys[i];
            context.pressed_report_ids[count] = context.pressed_report_ids[i];
            count++;
        }
    }
    for (size_t i = 0; i < usage_count; i++) {
        if (kept[i]) {
            context.pressed_usages[count] = usages[i];
            context.pressed_keys[count] = keys[i];
            context.pressed_report_ids[count] = report_id;
            count++;
        }
    }
    context.pressed_count = count;
}

error_t generic_keyboard_read_key(Device* device, KeyboardKeyData* data) {
    auto* context = get_context(device);
    *data = {};
    mutex_lock(&context->key_mutex);
    if (context->key_count > 0) {
        *data = context->key_queue[context->key_head];
        context->key_head = (context->key_head + 1) % KEY_QUEUE_SIZE;
        context->key_count--;
        data->continue_reading = context->key_count > 0;
    }
    mutex_unlock(&context->key_mutex);
    return ERROR_NONE;
}

const KeyboardApi KEYBOARD_API = {
    .capabilities = 0,
    .read_key = generic_keyboard_read_key,
    .get_backlight = nullptr,
};

// endregion

// region Mouse

void handle_mouse_report(GenericHid& context, uint8_t report_id, const uint8_t* data, size_t length) {
    if (!context.mouse_added) {
        return;
    }
    bool has_mouse_fields = false;
    bool has_button_fields = false;
    uint8_t buttons = 0;
    int32_t dx = 0;
    int32_t dy = 0;
    int32_t wheel = 0;

    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (field.report_id != report_id || !is_mouse_field(field)) {
            continue;
        }
        has_mouse_fields = true;
        for (uint16_t k = 0; k < field.count; k++) {
            const int32_t value = hid_field_get_value(&field, data, length, k);
            const uint16_t usage = hid_field_get_usage(&field, k, value);
            if (field.usage_page == HID_PAGE_BUTTON) {
                has_button_fields = true;
                if (value != 0 && usage >= 1 && usage <= MOUSE_BUTTON_COUNT) {
                    buttons |= 1 << (usage - 1);
                }
            } else if ((field.flags & HID_FIELD_FLAG_RELATIVE) != 0) {
                switch (usage) {
                    case HID_USAGE_GENERIC_DESKTOP_X: dx += value; break;
                    case HID_USAGE_GENERIC_DESKTOP_Y: dy += value; break;
                    case HID_USAGE_GENERIC_DESKTOP_WHEEL: wheel += value; break;
                    default: break;
                }
            }
        }
    }
    if (!has_mouse_fields) {
        return;
    }
    // Buttons of other reports stay held, e.g. while a report of its own moves the mouse
    if (has_button_fields) {
        context.mouse_buttons_by_report[report_id] = buttons;
        uint8_t all_buttons = 0;
        for (uint8_t report_buttons : context.mouse_buttons_by_report) {
            all_buttons |= report_buttons;
        }
        context.mouse_buttons.store(all_buttons);
    }
    context.mouse_dx.fetch_add(dx);
    context.mouse_dy.fetch_add(dy);
    context.mouse_wheel.fetch_add(wheel);
}

error_t generic_mouse_read_delta(Device* device, int32_t* out_dx, int32_t* out_dy) {
    auto* context = get_context(device);
    *out_dx = context->mouse_dx.exchange(0);
    *out_dy = context->mouse_dy.exchange(0);
    return ERROR_NONE;
}

error_t generic_mouse_get_button_pressed(Device* device, uint8_t index, bool* out_pressed) {
    *out_pressed = (get_context(device)->mouse_buttons.load() & (1 << index)) != 0;
    return ERROR_NONE;
}

error_t generic_mouse_read_wheel(Device* device, int32_t* out_delta) {
    auto* context = get_context(device);
    if (!context->mouse_has_wheel) {
        *out_delta = 0;
        return ERROR_NOT_SUPPORTED;
    }
    *out_delta = context->mouse_wheel.exchange(0);
    return ERROR_NONE;
}

const MouseApi MOUSE_API = {
    .button_count = MOUSE_BUTTON_COUNT,
    .read_delta = generic_mouse_read_delta,
    .get_button_pressed = generic_mouse_get_button_pressed,
    .read_wheel = generic_mouse_read_wheel,
};

// endregion

// region Gamepad

/** What a control of the descriptor is mapped to, besides a GamepadButton (0 or more) */
enum GamepadControl : int8_t {
    GAMEPAD_CONTROL_NONE = -1,
    GAMEPAD_CONTROL_DPAD = -2,
    GAMEPAD_CONTROL_LEFT_TRIGGER = -3,
    GAMEPAD_CONTROL_RIGHT_TRIGGER = -4,
};

/** The usual order of the buttons of HID gamepads (Android, Linux), which the Xbox controllers use too */
constexpr int8_t STANDARD_BUTTON_USAGES[] = {
    GAMEPAD_CONTROL_NONE,
    GAMEPAD_BUTTON_SOUTH,
    GAMEPAD_BUTTON_EAST,
    GAMEPAD_CONTROL_NONE, // C
    GAMEPAD_BUTTON_WEST,
    GAMEPAD_BUTTON_NORTH,
    GAMEPAD_CONTROL_NONE, // Z
    GAMEPAD_BUTTON_LEFT_SHOULDER,
    GAMEPAD_BUTTON_RIGHT_SHOULDER,
    GAMEPAD_CONTROL_LEFT_TRIGGER,
    GAMEPAD_CONTROL_RIGHT_TRIGGER,
    GAMEPAD_BUTTON_BACK,
    GAMEPAD_BUTTON_START,
    GAMEPAD_BUTTON_GUIDE,
    GAMEPAD_BUTTON_LEFT_STICK,
    GAMEPAD_BUTTON_RIGHT_STICK,
};

/** Directions of a hat switch, clockwise from up */
constexpr uint8_t HAT_DIRECTIONS[] = {
    GAMEPAD_HAT_UP,
    GAMEPAD_HAT_UP | GAMEPAD_HAT_RIGHT,
    GAMEPAD_HAT_RIGHT,
    GAMEPAD_HAT_DOWN | GAMEPAD_HAT_RIGHT,
    GAMEPAD_HAT_DOWN,
    GAMEPAD_HAT_DOWN | GAMEPAD_HAT_LEFT,
    GAMEPAD_HAT_LEFT,
    GAMEPAD_HAT_UP | GAMEPAD_HAT_LEFT,
};

constexpr uint32_t DPAD_BUTTONS = (1UL << GAMEPAD_BUTTON_DPAD_UP) | (1UL << GAMEPAD_BUTTON_DPAD_DOWN) |
    (1UL << GAMEPAD_BUTTON_DPAD_LEFT) | (1UL << GAMEPAD_BUTTON_DPAD_RIGHT);

bool is_desktop_axis(uint16_t usage) {
    return usage >= HID_USAGE_GENERIC_DESKTOP_X && usage <= HID_USAGE_GENERIC_DESKTOP_DIAL;
}

bool is_dpad_usage(uint16_t usage) {
    return usage >= HID_USAGE_GENERIC_DESKTOP_DPAD_UP && usage <= HID_USAGE_GENERIC_DESKTOP_DPAD_LEFT;
}

GamepadButton dpad_button(uint16_t usage) {
    switch (usage) {
        case HID_USAGE_GENERIC_DESKTOP_DPAD_UP: return GAMEPAD_BUTTON_DPAD_UP;
        case HID_USAGE_GENERIC_DESKTOP_DPAD_DOWN: return GAMEPAD_BUTTON_DPAD_DOWN;
        case HID_USAGE_GENERIC_DESKTOP_DPAD_RIGHT: return GAMEPAD_BUTTON_DPAD_RIGHT;
        default: return GAMEPAD_BUTTON_DPAD_LEFT;
    }
}

bool has_usage(const GenericHid& context, uint16_t page, uint16_t usage) {
    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (!is_gamepad_field(field) || field.usage_page != page || field.count == 0) {
            continue;
        }
        // A variable field only holds the usages of its values, an array field can report any usage of its range
        uint32_t last = field.usage_max;
        if ((field.flags & HID_FIELD_FLAG_VARIABLE) != 0) {
            last = std::min<uint32_t>(last, static_cast<uint32_t>(field.usage_min) + field.count - 1);
        }
        if (field.usage_min <= usage && last >= usage) {
            return true;
        }
    }
    return false;
}

int8_t& desktop_axis(GenericHid& context, uint16_t usage) {
    return context.gamepad_desktop_axes[usage - HID_USAGE_GENERIC_DESKTOP_X];
}

/**
 * Maps the controls of the descriptor to the standard layout.
 * The right stick is Z and Rz when the gamepad has both, else Rx and Ry. Analog triggers are Brake and Accelerator,
 * else the Rx and Ry that the right stick left. Without analog triggers, buttons 9 and 10 are the triggers.
 * The controls that are left become the extra buttons, axes and hats.
 */
void build_gamepad_layout(GenericHid& context) {
    auto& info = context.gamepad_info;
    for (auto& axis : context.gamepad_desktop_axes) {
        axis = GAMEPAD_CONTROL_NONE;
    }
    auto assign = [&](int8_t& slot, uint16_t page, uint16_t usage, GamepadAxis axis) {
        if (slot == GAMEPAD_CONTROL_NONE && has_usage(context, page, usage) && (info.axes & (1U << axis)) == 0) {
            slot = static_cast<int8_t>(axis);
            info.axes |= 1U << axis;
        }
    };
    assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_X), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_X, GAMEPAD_AXIS_LEFT_X);
    assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_Y), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_Y, GAMEPAD_AXIS_LEFT_Y);
    if (has_usage(context, HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_Z) && has_usage(context, HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_RZ)) {
        assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_Z), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_Z, GAMEPAD_AXIS_RIGHT_X);
        assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_RZ), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_RZ, GAMEPAD_AXIS_RIGHT_Y);
    } else {
        assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_RX), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_RX, GAMEPAD_AXIS_RIGHT_X);
        assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_RY), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_RY, GAMEPAD_AXIS_RIGHT_Y);
    }
    assign(context.gamepad_brake_axis, HID_PAGE_SIMULATION, HID_USAGE_SIMULATION_BRAKE, GAMEPAD_AXIS_LEFT_TRIGGER);
    assign(context.gamepad_accelerator_axis, HID_PAGE_SIMULATION, HID_USAGE_SIMULATION_ACCELERATOR, GAMEPAD_AXIS_RIGHT_TRIGGER);
    assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_RX), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_RX, GAMEPAD_AXIS_LEFT_TRIGGER);
    assign(desktop_axis(context, HID_USAGE_GENERIC_DESKTOP_RY), HID_PAGE_GENERIC_DESKTOP, HID_USAGE_GENERIC_DESKTOP_RY, GAMEPAD_AXIS_RIGHT_TRIGGER);
    int extra_axis = GAMEPAD_AXIS_EXTRA_1;
    for (uint16_t usage = HID_USAGE_GENERIC_DESKTOP_X; usage <= HID_USAGE_GENERIC_DESKTOP_DIAL && extra_axis < GAMEPAD_AXIS_MAX; usage++) {
        if (desktop_axis(context, usage) == GAMEPAD_CONTROL_NONE && has_usage(context, HID_PAGE_GENERIC_DESKTOP, usage)) {
            assign(desktop_axis(context, usage), HID_PAGE_GENERIC_DESKTOP, usage, static_cast<GamepadAxis>(extra_axis++));
        }
    }

    const bool analog_left_trigger = (info.axes & (1U << GAMEPAD_AXIS_LEFT_TRIGGER)) != 0;
    const bool analog_right_trigger = (info.axes & (1U << GAMEPAD_AXIS_RIGHT_TRIGGER)) != 0;
    int extra_button = GAMEPAD_BUTTON_EXTRA_1;
    context.gamepad_buttons[0] = GAMEPAD_CONTROL_NONE;
    for (uint16_t usage = 1; usage <= GAMEPAD_BUTTON_USAGE_MAX; usage++) {
        int8_t control = usage < sizeof(STANDARD_BUTTON_USAGES) ? STANDARD_BUTTON_USAGES[usage] : static_cast<int8_t>(GAMEPAD_CONTROL_NONE);
        if ((control == GAMEPAD_CONTROL_LEFT_TRIGGER && analog_left_trigger) || (control == GAMEPAD_CONTROL_RIGHT_TRIGGER && analog_right_trigger)) {
            control = GAMEPAD_CONTROL_NONE;
        }
        if (!has_usage(context, HID_PAGE_BUTTON, usage)) {
            context.gamepad_buttons[usage] = control;
            continue;
        }
        if (control == GAMEPAD_CONTROL_NONE && extra_button < GAMEPAD_BUTTON_MAX) {
            control = static_cast<int8_t>(extra_button++);
        }
        context.gamepad_buttons[usage] = control;
        if (control >= 0) {
            info.buttons |= 1UL << control;
        } else if (control == GAMEPAD_CONTROL_LEFT_TRIGGER) {
            info.axes |= 1U << GAMEPAD_AXIS_LEFT_TRIGGER;
        } else if (control == GAMEPAD_CONTROL_RIGHT_TRIGGER) {
            info.axes |= 1U << GAMEPAD_AXIS_RIGHT_TRIGGER;
        }
    }

    // The first hat switch is the main D-pad, unless the gamepad has D-pad buttons
    bool has_dpad = false;
    for (uint16_t usage = HID_USAGE_GENERIC_DESKTOP_DPAD_UP; usage <= HID_USAGE_GENERIC_DESKTOP_DPAD_LEFT; usage++) {
        has_dpad |= has_usage(context, HID_PAGE_GENERIC_DESKTOP, usage);
    }
    context.gamepad_hat_count = 0;
    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (!is_gamepad_field(field) || field.usage_page != HID_PAGE_GENERIC_DESKTOP || (field.flags & HID_FIELD_FLAG_VARIABLE) == 0) {
            continue;
        }
        // One field can hold several hats
        for (uint16_t k = 0; k < field.count && context.gamepad_hat_count < std::size(context.gamepad_hats); k++) {
            if (hid_field_get_usage(&field, k, 0) != HID_USAGE_GENERIC_DESKTOP_HAT_SWITCH) {
                continue;
            }
            int8_t control;
            if (!has_dpad) {
                control = GAMEPAD_CONTROL_DPAD;
                has_dpad = true;
            } else if (info.hat_count < GAMEPAD_HAT_MAX) {
                control = static_cast<int8_t>(info.hat_count++);
            } else {
                break;
            }
            context.gamepad_hats[context.gamepad_hat_count++] = { static_cast<uint16_t>(i), k, control };
        }
    }
    if (has_dpad) {
        info.buttons |= DPAD_BUTTONS;
    }
}

int16_t scale_axis(const HidField& field, int32_t value, bool trigger) {
    if (field.logical_max <= field.logical_min) {
        return 0;
    }
    const int64_t range = static_cast<int64_t>(field.logical_max) - field.logical_min;
    int64_t offset = static_cast<int64_t>(value) - field.logical_min;
    offset = offset < 0 ? 0 : (offset > range ? range : offset);
    if (trigger) {
        return static_cast<int16_t>(offset * GAMEPAD_AXIS_VALUE_MAX / range);
    }
    return static_cast<int16_t>(offset * (GAMEPAD_AXIS_VALUE_MAX - GAMEPAD_STICK_MIN) / range + GAMEPAD_STICK_MIN);
}

/** @return GAMEPAD_HAT_* bits, none when the value is outside of the logical range (the null state) */
uint8_t hat_direction(const HidField& field, int32_t value) {
    if (value < field.logical_min || value > field.logical_max) {
        return 0;
    }
    const int32_t positions = field.logical_max - field.logical_min + 1;
    const int32_t index = value - field.logical_min;
    if (positions == 8) {
        return HAT_DIRECTIONS[index];
    }
    if (positions == 4) {
        return HAT_DIRECTIONS[index * 2];
    }
    return 0;
}

int8_t axis_of(GenericHid& context, uint16_t page, uint16_t usage) {
    if (page == HID_PAGE_GENERIC_DESKTOP && is_desktop_axis(usage)) {
        return desktop_axis(context, usage);
    }
    if (page == HID_PAGE_SIMULATION && usage == HID_USAGE_SIMULATION_BRAKE) {
        return context.gamepad_brake_axis;
    }
    if (page == HID_PAGE_SIMULATION && usage == HID_USAGE_SIMULATION_ACCELERATOR) {
        return context.gamepad_accelerator_axis;
    }
    return GAMEPAD_CONTROL_NONE;
}

void handle_gamepad_report(GenericHid& context, uint8_t report_id, const uint8_t* data, size_t length) {
    if (!context.gamepad_added) {
        return;
    }
    // Only the controls of this report change
    uint32_t owned_buttons = 0;
    uint32_t pressed = 0;
    uint8_t owned_axes = 0;
    int16_t axes[GAMEPAD_AXIS_MAX] = {};
    uint8_t owned_hats = 0;
    uint8_t hats[GAMEPAD_HAT_MAX] = {};
    bool has_gamepad_fields = false;

    auto set_axis = [&](int8_t axis, int16_t value) {
        owned_axes |= 1U << axis;
        axes[axis] = value;
    };
    auto set_button = [&](int8_t control, bool down) {
        if (control >= 0) {
            owned_buttons |= 1UL << control;
            pressed |= down ? 1UL << control : 0;
        } else if (control == GAMEPAD_CONTROL_LEFT_TRIGGER) {
            set_axis(GAMEPAD_AXIS_LEFT_TRIGGER, down ? GAMEPAD_AXIS_VALUE_MAX : 0);
        } else if (control == GAMEPAD_CONTROL_RIGHT_TRIGGER) {
            set_axis(GAMEPAD_AXIS_RIGHT_TRIGGER, down ? GAMEPAD_AXIS_VALUE_MAX : 0);
        }
    };

    // A short report would read its missing values as 0, which is full deflection for an unsigned stick
    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (field.report_id != report_id || !is_gamepad_field(field)) {
            continue;
        }
        const uint32_t bit_end = field.bit_offset + static_cast<uint32_t>(field.count) * field.bit_size;
        if ((bit_end + 7) / 8 > length) {
            return;
        }
    }

    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (field.report_id != report_id || !is_gamepad_field(field)) {
            continue;
        }
        has_gamepad_fields = true;
        const bool variable = (field.flags & HID_FIELD_FLAG_VARIABLE) != 0;

        if (field.usage_page == HID_PAGE_BUTTON) {
            // An array only lists the pressed buttons, so all of its buttons are released first
            if (!variable) {
                for (uint32_t usage = field.usage_min; usage <= field.usage_max && usage <= GAMEPAD_BUTTON_USAGE_MAX; usage++) {
                    set_button(context.gamepad_buttons[usage], false);
                }
            }
            for (uint16_t k = 0; k < field.count; k++) {
                const int32_t value = hid_field_get_value(&field, data, length, k);
                const uint16_t usage = hid_field_get_usage(&field, k, value);
                if (usage == 0 || usage > GAMEPAD_BUTTON_USAGE_MAX || (!variable && value == 0)) {
                    continue;
                }
                set_button(context.gamepad_buttons[usage], !variable || value != 0);
            }
            continue;
        }

        if (!variable) {
            continue;
        }
        for (size_t h = 0; h < context.gamepad_hat_count; h++) {
            const auto& hat = context.gamepad_hats[h];
            if (hat.field != i) {
                continue;
            }
            const uint8_t direction = hat_direction(field, hid_field_get_value(&field, data, length, hat.element));
            if (hat.control == GAMEPAD_CONTROL_DPAD) {
                owned_buttons |= DPAD_BUTTONS;
                pressed |= (direction & GAMEPAD_HAT_UP) != 0 ? 1UL << GAMEPAD_BUTTON_DPAD_UP : 0;
                pressed |= (direction & GAMEPAD_HAT_DOWN) != 0 ? 1UL << GAMEPAD_BUTTON_DPAD_DOWN : 0;
                pressed |= (direction & GAMEPAD_HAT_LEFT) != 0 ? 1UL << GAMEPAD_BUTTON_DPAD_LEFT : 0;
                pressed |= (direction & GAMEPAD_HAT_RIGHT) != 0 ? 1UL << GAMEPAD_BUTTON_DPAD_RIGHT : 0;
            } else {
                owned_hats |= 1U << hat.control;
                hats[hat.control] = direction;
            }
        }
        for (uint16_t k = 0; k < field.count; k++) {
            const int32_t value = hid_field_get_value(&field, data, length, k);
            const uint16_t usage = hid_field_get_usage(&field, k, value);
            if (field.usage_page == HID_PAGE_GENERIC_DESKTOP && is_dpad_usage(usage)) {
                set_button(static_cast<int8_t>(dpad_button(usage)), value != 0);
                continue;
            }
            const int8_t axis = axis_of(context, field.usage_page, usage);
            if (axis >= 0) {
                set_axis(axis, scale_axis(field, value, axis == GAMEPAD_AXIS_LEFT_TRIGGER || axis == GAMEPAD_AXIS_RIGHT_TRIGGER));
            }
        }
    }
    if (!has_gamepad_fields) {
        return;
    }

    mutex_lock(&context.gamepad_mutex);
    auto& state = context.gamepad_state;
    const GamepadState previous = state;
    state.buttons = (state.buttons & ~owned_buttons) | pressed;
    for (size_t a = 0; a < GAMEPAD_AXIS_MAX; a++) {
        if ((owned_axes & (1U << a)) != 0) {
            state.axes[a] = axes[a];
        }
    }
    for (size_t h = 0; h < GAMEPAD_HAT_MAX; h++) {
        if ((owned_hats & (1U << h)) != 0) {
            state.hats[h] = hats[h];
        }
    }
    const GamepadState current = state;
    mutex_unlock(&context.gamepad_mutex);
    gamepad_publish(&context.gamepad, &previous, &current);
}

error_t generic_gamepad_get_info(Device* device, GamepadInfo* out_info) {
    *out_info = get_context(device)->gamepad_info;
    return ERROR_NONE;
}

error_t generic_gamepad_get_state(Device* device, GamepadState* out_state) {
    auto* context = get_context(device);
    mutex_lock(&context->gamepad_mutex);
    *out_state = context->gamepad_state;
    mutex_unlock(&context->gamepad_mutex);
    return ERROR_NONE;
}

const GamepadApi GAMEPAD_API = {
    .get_info = generic_gamepad_get_info,
    .get_state = generic_gamepad_get_state,
    .set_rumble = nullptr,
};

// endregion

// region Consumer control

void handle_consumer_report(GenericHid& context, uint8_t report_id, const uint8_t* data, size_t length) {
    uint16_t usages[MAX_CONSUMER_USAGES] = {};
    size_t usage_count = 0;
    bool has_consumer_fields = false;

    for (size_t i = 0; i < context.field_count; i++) {
        const auto& field = context.fields[i];
        if (field.report_id != report_id || !is_consumer_field(field)) {
            continue;
        }
        has_consumer_fields = true;
        for (uint16_t k = 0; k < field.count; k++) {
            const int32_t value = hid_field_get_value(&field, data, length, k);
            if ((field.flags & HID_FIELD_FLAG_VARIABLE) != 0 && value == 0) {
                continue;
            }
            const uint16_t usage = hid_field_get_usage(&field, k, value);
            if (usage != 0 && usage_count < MAX_CONSUMER_USAGES) {
                usages[usage_count++] = usage;
            }
        }
    }
    if (!has_consumer_fields) {
        return;
    }

    for (size_t i = 0; i < context.consumer_count; i++) {
        if (context.consumer_report_ids[i] != report_id) {
            continue;
        }
        bool still_pressed = false;
        for (size_t j = 0; j < usage_count; j++) {
            if (usages[j] == context.consumer_usages[i]) {
                still_pressed = true;
                break;
            }
        }
        if (!still_pressed) {
            hid_emit_consumer_key(context.hid, context.consumer_usages[i], false);
        }
    }
    // Only the usages that fit in the list are pressed, so each press gets a release
    size_t room = MAX_CONSUMER_USAGES;
    for (size_t i = 0; i < context.consumer_count; i++) {
        if (context.consumer_report_ids[i] != report_id) {
            room--;
        }
    }
    bool held[MAX_CONSUMER_USAGES] = {};
    bool kept[MAX_CONSUMER_USAGES] = {};
    for (size_t i = 0; i < usage_count; i++) {
        for (size_t j = 0; j < context.consumer_count; j++) {
            if (context.consumer_report_ids[j] == report_id && context.consumer_usages[j] == usages[i]) {
                held[i] = true;
                break;
            }
        }
        if (!held[i]) {
            continue;
        }
        if (room > 0) {
            kept[i] = true;
            room--;
        } else {
            hid_emit_consumer_key(context.hid, usages[i], false);
        }
    }
    for (size_t i = 0; i < usage_count; i++) {
        if (!held[i] && room > 0) {
            kept[i] = true;
            room--;
            hid_emit_consumer_key(context.hid, usages[i], true);
        }
    }
    size_t count = 0;
    for (size_t i = 0; i < context.consumer_count; i++) {
        if (context.consumer_report_ids[i] != report_id) {
            context.consumer_usages[count] = context.consumer_usages[i];
            context.consumer_report_ids[count] = context.consumer_report_ids[i];
            count++;
        }
    }
    for (size_t i = 0; i < usage_count; i++) {
        if (kept[i]) {
            context.consumer_usages[count] = usages[i];
            context.consumer_report_ids[count] = report_id;
            count++;
        }
    }
    context.consumer_count = count;
}

// endregion

// region Child devices

error_t add_child(GenericHid& context, Device& child, char* name, const char* suffix, Driver* driver) {
    snprintf(name, NAME_SIZE, "%s_%s", context.hid->name, suffix);
    child = Device {};
    child.name = name;
    error_t error = device_construct(&child);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_driver_data(&child, &context);
    device_set_parent(&child, context.hid);
    device_set_driver(&child, driver);
    error = device_add(&child);
    if (error == ERROR_NONE) {
        error = device_start(&child);
        if (error != ERROR_NONE) {
            device_remove(&child);
        }
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to add %s: %s", name, error_to_string(error));
        device_destruct(&child);
    }
    return error;
}

/** Keeps the child when a reference to it is held, so it can be removed again later */
error_t remove_child(Device& child, bool& added) {
    if (!added) {
        return ERROR_NONE;
    }
    const error_t error = hid_device_stop_remove(&child);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to remove %s: %s", child.name, error_to_string(error));
        return error;
    }
    added = false;
    return ERROR_NONE;
}

/** Brings back a child after a removal that another child made pointless */
void restore_child(GenericHid& context, Device& child, bool was_added, bool& added, char* name, const char* suffix, Driver* driver) {
    if (!was_added) {
        return;
    }
    if (!added) {
        added = add_child(context, child, name, suffix, driver) == ERROR_NONE;
        return;
    }
    // In use, so its removal ended before it was destructed
    if (!device_is_added(&child) && device_add(&child) != ERROR_NONE) {
        LOG_E(TAG, "Failed to add %s again", child.name);
        return;
    }
    if (device_start(&child) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start %s again", child.name);
    }
}

// endregion

} // namespace

extern "C" {

extern Driver hid_generic_keyboard_driver;
extern Driver hid_generic_mouse_driver;
extern Driver hid_generic_gamepad_driver;

static void on_input_report(Device* device, uint8_t report_id, const uint8_t* data, size_t length) {
    auto& context = *get_context(device);
    handle_keyboard_report(context, report_id, data, length);
    handle_mouse_report(context, report_id, data, length);
    handle_gamepad_report(context, report_id, data, length);
    handle_consumer_report(context, report_id, data, length);
}

static error_t start_device(Device* device) {
    auto* context = tt::newObject<GenericHid>();
    if (context == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    context->hid = device;
    mutex_construct(&context->key_mutex);
    mutex_construct(&context->gamepad_mutex);

    const uint8_t* descriptor;
    size_t descriptor_length;
    if (hid_get_report_descriptor(device, &descriptor, &descriptor_length) != ERROR_NONE) {
        LOG_W(TAG, "%s has no report descriptor, using the boot keyboard layout", device->name);
        descriptor = BOOT_KEYBOARD_DESCRIPTOR;
        descriptor_length = sizeof(BOOT_KEYBOARD_DESCRIPTOR);
    }
    const size_t field_count = hid_descriptor_parse(descriptor, descriptor_length, context->fields, MAX_FIELDS);
    if (field_count > MAX_FIELDS) {
        LOG_W(TAG, "%s has %u fields, using the first %u", device->name, (unsigned)field_count, (unsigned)MAX_FIELDS);
    }
    context->field_count = field_count < MAX_FIELDS ? field_count : MAX_FIELDS;

    bool has_keyboard = false;
    bool has_mouse = false;
    bool has_gamepad = false;
    for (size_t i = 0; i < context->field_count; i++) {
        const auto& field = context->fields[i];
        has_keyboard |= is_keyboard_field(field);
        has_mouse |= is_mouse_field(field);
        has_gamepad |= is_gamepad_field(field);
        if (is_mouse_field(field) && (field.flags & HID_FIELD_FLAG_RELATIVE) != 0 && field.usage_page == HID_PAGE_GENERIC_DESKTOP &&
            field.usage_min <= HID_USAGE_GENERIC_DESKTOP_WHEEL && field.usage_max >= HID_USAGE_GENERIC_DESKTOP_WHEEL) {
            context->mouse_has_wheel = true;
        }
        if (!context->has_led_report && field.type == HID_REPORT_OUTPUT && field.usage_page == HID_PAGE_LED && is_keyboard_application(field.application)) {
            context->has_led_report = true;
            context->led_report_id = field.report_id;
            context->led_report_length = hid_descriptor_get_report_length(descriptor, descriptor_length, HID_REPORT_OUTPUT, field.report_id);
        }
    }

    device_set_driver_data(device, context);
    if (has_keyboard) {
        context->keyboard_added = add_child(*context, context->keyboard, context->keyboard_name, "keyboard", &hid_generic_keyboard_driver) == ERROR_NONE;
        send_leds(*context);
    }
    if (has_mouse) {
        context->mouse_added = add_child(*context, context->mouse, context->mouse_name, "mouse", &hid_generic_mouse_driver) == ERROR_NONE;
    }
    if (has_gamepad) {
        build_gamepad_layout(*context);
        context->gamepad_added = add_child(*context, context->gamepad, context->gamepad_name, "gamepad", &hid_generic_gamepad_driver) == ERROR_NONE;
    }
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    auto* context = get_context(device);
    // The children live in the context, which stays until no references to them are held
    const bool had_keyboard = context->keyboard_added;
    const bool had_mouse = context->mouse_added;
    const bool had_gamepad = context->gamepad_added;
    // Controls held while the gamepad goes away would stay pressed. A gamepad that stays gets its state from the next report.
    if (had_gamepad) {
        mutex_lock(&context->gamepad_mutex);
        const GamepadState previous = context->gamepad_state;
        context->gamepad_state = GamepadState {};
        const GamepadState released = context->gamepad_state;
        mutex_unlock(&context->gamepad_mutex);
        gamepad_publish(&context->gamepad, &previous, &released);
    }
    const error_t keyboard_error = remove_child(context->keyboard, context->keyboard_added);
    const error_t mouse_error = remove_child(context->mouse, context->mouse_added);
    const error_t gamepad_error = remove_child(context->gamepad, context->gamepad_added);
    if (keyboard_error != ERROR_NONE || mouse_error != ERROR_NONE || gamepad_error != ERROR_NONE) {
        // The device keeps this driver, so it keeps its children too
        if (hid_is_replacing_driver(device)) {
            restore_child(*context, context->keyboard, had_keyboard, context->keyboard_added, context->keyboard_name, "keyboard", &hid_generic_keyboard_driver);
            restore_child(*context, context->mouse, had_mouse, context->mouse_added, context->mouse_name, "mouse", &hid_generic_mouse_driver);
            restore_child(*context, context->gamepad, had_gamepad, context->gamepad_added, context->gamepad_name, "gamepad", &hid_generic_gamepad_driver);
        }
        return ERROR_RESOURCE_BUSY;
    }
    // Media keys held while the device goes away would stay pressed
    for (size_t i = 0; i < context->consumer_count; i++) {
        hid_emit_consumer_key(context->hid, context->consumer_usages[i], false);
    }
    device_set_driver_data(device, nullptr);
    mutex_destruct(&context->key_mutex);
    mutex_destruct(&context->gamepad_mutex);
    tt::deleteObject(context);
    return ERROR_NONE;
}

static const HidDriverApi HID_GENERIC_API = {
    .on_input_report = on_input_report,
};

Driver hid_generic_driver = {
    .name = "hid_generic",
    .compatible = (const char*[]) { HID_COMPATIBLE_GENERIC, nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &HID_GENERIC_API,
    .device_type = &HID_DEVICE_TYPE,
    .internal = nullptr,
};

Driver hid_generic_keyboard_driver = {
    .name = "hid_generic_keyboard",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &KEYBOARD_API,
    .device_type = &KEYBOARD_TYPE,
    .internal = nullptr,
};

Driver hid_generic_mouse_driver = {
    .name = "hid_generic_mouse",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &MOUSE_API,
    .device_type = &MOUSE_TYPE,
    .internal = nullptr,
};

Driver hid_generic_gamepad_driver = {
    .name = "hid_generic_gamepad",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &GAMEPAD_API,
    .device_type = &GAMEPAD_TYPE,
    .internal = nullptr,
};

} // extern "C"
