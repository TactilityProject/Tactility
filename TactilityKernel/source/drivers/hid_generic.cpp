// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/hid.h>
#include <tactility/drivers/hid_internal.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/mouse.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <atomic>
#include <cstdio>
#include <cstring>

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

bool is_keyboard_field(const HidField& field) {
    return field.type == HID_REPORT_INPUT && is_keyboard_application(field.application) && field.usage_page == HID_PAGE_KEYBOARD;
}

bool is_mouse_field(const HidField& field) {
    if (field.type != HID_REPORT_INPUT || !is_mouse_application(field.application)) {
        return false;
    }
    return field.usage_page == HID_PAGE_BUTTON || field.usage_page == HID_PAGE_GENERIC_DESKTOP;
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

static void on_input_report(Device* device, uint8_t report_id, const uint8_t* data, size_t length) {
    auto& context = *get_context(device);
    handle_keyboard_report(context, report_id, data, length);
    handle_mouse_report(context, report_id, data, length);
    handle_consumer_report(context, report_id, data, length);
}

static error_t start_device(Device* device) {
    auto* context = tt::newObject<GenericHid>();
    if (context == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    context->hid = device;
    mutex_construct(&context->key_mutex);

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
    for (size_t i = 0; i < context->field_count; i++) {
        const auto& field = context->fields[i];
        has_keyboard |= is_keyboard_field(field);
        has_mouse |= is_mouse_field(field);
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
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    auto* context = get_context(device);
    // The children live in the context, which stays until no references to them are held
    const bool had_keyboard = context->keyboard_added;
    const bool had_mouse = context->mouse_added;
    const error_t keyboard_error = remove_child(context->keyboard, context->keyboard_added);
    const error_t mouse_error = remove_child(context->mouse, context->mouse_added);
    if (keyboard_error != ERROR_NONE || mouse_error != ERROR_NONE) {
        // The device keeps this driver, so it keeps its children too
        if (hid_is_replacing_driver(device)) {
            restore_child(*context, context->keyboard, had_keyboard, context->keyboard_added, context->keyboard_name, "keyboard", &hid_generic_keyboard_driver);
            restore_child(*context, context->mouse, had_mouse, context->mouse_added, context->mouse_name, "mouse", &hid_generic_mouse_driver);
        }
        return ERROR_RESOURCE_BUSY;
    }
    // Media keys held while the device goes away would stay pressed
    for (size_t i = 0; i < context->consumer_count; i++) {
        hid_emit_consumer_key(context->hid, context->consumer_usages[i], false);
    }
    device_set_driver_data(device, nullptr);
    mutex_destruct(&context->key_mutex);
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

} // extern "C"
