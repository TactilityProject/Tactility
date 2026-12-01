// SPDX-License-Identifier: Apache-2.0
#include <lilygo/drivers/tdeck_keyboard.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/log.h>

#include <cstdlib>
#include <cstring>

#define TAG "TdeckKeyboard"
#define GET_CONFIG(device) (static_cast<const TdeckKeyboardConfig*>((device)->config))

static constexpr TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(100);

// Switches the keyboard controller to report the state of the key matrix. Older controller firmware ignores it.
static constexpr uint8_t CMD_MODE_RAW = 0x03;

static constexpr uint8_t COLUMNS = 5;
static constexpr uint8_t ROWS = 7;

// Keys without a character, at [column][row]
static constexpr uint8_t KEY_NONE = 0;
static constexpr uint8_t KEY_SYMBOL = 1;
static constexpr uint8_t KEY_ALT = 2;
static constexpr uint8_t KEY_SHIFT = 3;

static constexpr uint8_t KEYMAP[COLUMNS][ROWS] = {
    { 'q', 'w', KEY_SYMBOL, 'a', KEY_ALT, ' ', KEY_NONE },
    { 'e', 's', 'd', 'p', 'x', 'z', KEY_SHIFT },
    { 'r', 'g', 't', KEY_SHIFT, 'v', 'c', 'f' },
    { 'u', 'h', 'y', CODEPOINT_ENTER, 'b', 'n', 'j' },
    { 'o', 'l', 'i', CODEPOINT_BACKSPACE, '$', 'm', 'k' },
};

// The keys while Symbol is held. The other keys have no symbol.
static constexpr uint8_t KEYMAP_SYMBOL[COLUMNS][ROWS] = {
    { '#', '1', KEY_NONE, '*', KEY_NONE, KEY_NONE, '0' },
    { '2', '4', '5', '@', '8', '7', KEY_NONE },
    { '3', '/', '(', KEY_NONE, '?', '9', '6' },
    { '_', ':', ')', CODEPOINT_ENTER, '!', ',', ';' },
    { '+', '"', '-', CODEPOINT_BACKSPACE, KEY_NONE, '.', '\'' },
};

enum class Mode : uint8_t {
    // The raw mode command was sent, but the replies didn't show yet whether the controller supports it
    Unknown,
    // The controller reports one character per key press
    Key,
    // The controller reports the state of the key matrix
    Raw
};

struct TdeckKeyboardInternal {
    Mode mode;
    bool raw_mode_requested;
    // In key mode the controller only reports the currently pressed key (0x00 = none) and
    // never a release event, so release events are synthesized by comparing against this.
    uint8_t last_key;
    // In raw mode: the matrix as last read, one bit per row in each column
    uint8_t matrix[COLUMNS];
    // In raw mode: the matrix as far as its changes were reported
    uint8_t reported[COLUMNS];
    // In raw mode: the character that was reported for each pressed key, so its release reports the same one
    uint8_t pressed_keys[COLUMNS][ROWS];
};

// region Driver lifecycle

static error_t start(Device* device) {
    auto* parent = device_get_parent(device);
    check(device_get_type(parent) == &I2C_CONTROLLER_TYPE);

    // We don't check whether the device is present, because it doesn't respond reliably at boot

    auto* internal = static_cast<TdeckKeyboardInternal*>(malloc(sizeof(TdeckKeyboardInternal)));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    memset(internal, 0, sizeof(TdeckKeyboardInternal));
    internal->mode = Mode::Unknown;

    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<TdeckKeyboardInternal*>(device_get_driver_data(device));
    free(internal);
    return ERROR_NONE;
}

// endregion

// region KeyboardApi

static void report_key_mode_key(TdeckKeyboardInternal* internal, uint8_t read_buffer, KeyboardKeyData* data) {
    // This controller never buffers more than one key event.
    data->continue_reading = false;

    if (read_buffer == 0 && internal->last_key != 0) {
        data->key = internal->last_key;
        data->pressed = false;
    } else if (read_buffer != 0) {
        // Return key is keycode 10, but keyboard passes 13
        if (read_buffer == 13) {
            read_buffer = 10;
        }
        data->key = read_buffer;
        data->pressed = true;
    } else {
        data->key = 0;
        data->pressed = false;
    }

    internal->last_key = read_buffer;
}

static bool is_pressed(const uint8_t* matrix, uint8_t column, uint8_t row) {
    return (matrix[column] & (1U << row)) != 0;
}

/** Reports the first change of the matrix that wasn't reported yet. Modifier keys only change the state. */
static void report_raw_mode_change(TdeckKeyboardInternal* internal, KeyboardKeyData* data) {
    const uint8_t* matrix = internal->matrix;
    const bool symbol = is_pressed(matrix, 0, 2);
    const bool alt = is_pressed(matrix, 0, 4);
    const bool shift = is_pressed(matrix, 1, 6) || is_pressed(matrix, 2, 3);

    data->key = 0;
    data->pressed = false;
    for (uint8_t column = 0; column < COLUMNS && data->key == 0; column++) {
        const uint8_t changed = matrix[column] ^ internal->reported[column];
        for (uint8_t row = 0; row < ROWS && data->key == 0; row++) {
            const uint8_t bit = 1U << row;
            if ((changed & bit) == 0) {
                continue;
            }
            internal->reported[column] ^= bit;
            uint8_t& pressed_key = internal->pressed_keys[column][row];
            if ((matrix[column] & bit) == 0) {
                data->key = pressed_key;
                pressed_key = 0;
                continue;
            }
            uint8_t key = symbol ? KEYMAP_SYMBOL[column][row] : KEYMAP[column][row];
            // The controller toggles the keyboard backlight with Alt+B
            if (key <= KEY_SHIFT || (alt && key == 'b')) {
                continue;
            }
            if (shift && key >= 'a' && key <= 'z') {
                key = static_cast<uint8_t>(key - 'a' + 'A');
            }
            pressed_key = key;
            data->key = key;
            data->pressed = true;
            data->alt = alt;
            data->modifiers = (alt ? KEYBOARD_MODIFIER_ALT : 0) | (shift ? KEYBOARD_MODIFIER_SHIFT : 0);
        }
    }
    data->continue_reading = memcmp(internal->reported, matrix, COLUMNS) != 0;
}

/**
 * Chooses the mode from the reply to a raw mode read, while the mode is unknown.
 * The reply of the matrix has 7 bits per column, and keys in different columns make its bytes differ.
 * A controller without raw mode replies with one character, and fills the other bytes with the same value.
 */
static Mode detect_mode(const uint8_t* reply) {
    bool same_fill = true;
    for (uint8_t i = 0; i < COLUMNS; i++) {
        if ((reply[i] & 0x80) != 0) {
            return Mode::Key;
        }
        if (i > 1 && reply[i] != reply[1]) {
            same_fill = false;
        }
    }
    if (!same_fill) {
        return Mode::Raw;
    }
    // The filling repeats the character
    if (reply[0] != 0 && reply[1] == reply[0]) {
        return Mode::Key;
    }
    return Mode::Unknown;
}

static error_t read_key_mode(Device* device, TdeckKeyboardInternal* internal, KeyboardKeyData* data) {
    uint8_t read_buffer = 0;
    if (i2c_controller_read(device_get_parent(device), GET_CONFIG(device)->address, &read_buffer, 1, I2C_TIMEOUT) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }
    report_key_mode_key(internal, read_buffer, data);
    return ERROR_NONE;
}

static error_t tdeck_keyboard_read_key(Device* device, KeyboardKeyData* data) {
    auto* parent = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;
    auto* internal = static_cast<TdeckKeyboardInternal*>(device_get_driver_data(device));

    if (internal->mode == Mode::Key) {
        return read_key_mode(device, internal, data);
    }

    // The controller doesn't respond reliably at boot, so the command is sent until it succeeds
    if (!internal->raw_mode_requested) {
        if (i2c_controller_write(parent, address, &CMD_MODE_RAW, 1, I2C_TIMEOUT) != ERROR_NONE) {
            return read_key_mode(device, internal, data);
        }
        internal->raw_mode_requested = true;
    }

    if (internal->mode == Mode::Raw && memcmp(internal->reported, internal->matrix, COLUMNS) != 0) {
        report_raw_mode_change(internal, data);
        return ERROR_NONE;
    }

    uint8_t reply[COLUMNS] = {};
    if (i2c_controller_read(parent, address, reply, COLUMNS, I2C_TIMEOUT) != ERROR_NONE) {
        if (internal->mode == Mode::Raw) {
            return ERROR_RESOURCE;
        }
        // A controller without raw mode might not support longer reads
        error_t result = read_key_mode(device, internal, data);
        if (result == ERROR_NONE) {
            LOG_I(TAG, "Keyboard controller has no raw mode");
            internal->mode = Mode::Key;
        }
        return result;
    }

    if (internal->mode == Mode::Unknown) {
        internal->mode = detect_mode(reply);
        if (internal->mode == Mode::Raw) {
            LOG_I(TAG, "Keyboard controller has raw mode");
            // The key that was reported as a character is released, and the matrix reports it again
            if (internal->last_key != 0) {
                data->key = internal->last_key;
                data->pressed = false;
                data->continue_reading = false;
                internal->last_key = 0;
                return ERROR_NONE;
            }
        } else if (internal->mode == Mode::Key) {
            LOG_I(TAG, "Keyboard controller has no raw mode");
        }
    }

    if (internal->mode == Mode::Raw) {
        memcpy(internal->matrix, reply, COLUMNS);
        report_raw_mode_change(internal, data);
    } else {
        uint8_t key = reply[0];
        // Before the mode is known, a column bit of the matrix isn't taken for a character.
        // In key mode the controller sends no other characters below 0x20.
        if (internal->mode == Mode::Unknown && key < 0x20 && key != 0x08 && key != 0x0C && key != 0x0D) {
            key = 0;
        }
        report_key_mode_key(internal, key, data);
    }
    return ERROR_NONE;
}

// endregion

static const KeyboardApi tdeck_keyboard_api = {
    .capabilities = 0,
    .read_key = tdeck_keyboard_read_key,
    .get_backlight = nullptr,
};

Driver tdeck_keyboard_driver = {
    .name = "tdeck_keyboard",
    .compatible = (const char*[]) { "lilygo,tdeck-keyboard", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &tdeck_keyboard_api,
    .device_type = &KEYBOARD_TYPE,
    .internal = nullptr
};
