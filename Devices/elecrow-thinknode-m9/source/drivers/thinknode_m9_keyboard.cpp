// SPDX-License-Identifier: Apache-2.0
#include <drivers/thinknode_m9_keyboard.h>

#include <app/manager.h>
#include <app/start.h>
#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/file_ops.h>

#include <cstdlib>

#define GET_CONFIG(device) (static_cast<const ThinknodeM9KeyboardConfig*>((device)->config))

static constexpr TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(50);
static constexpr uint8_t REGISTER_KEY = 0x01;
static constexpr uint8_t REGISTER_LONG_PRESS = 0x03;
static constexpr uint16_t LONG_PRESS_MS = 700;

// Codes of keys without a character
static constexpr uint8_t CODE_NONE = 0x00;
static constexpr uint8_t CODE_BACKSPACE = 0x08;
static constexpr uint8_t CODE_ENTER = 0x0D;
static constexpr uint8_t CODE_CHAT = 0x81;
static constexpr uint8_t CODE_HOME = 0x82;
static constexpr uint8_t CODE_MAPS = 0x85;
static constexpr uint8_t CODE_BACKSPACE_LONG = 0x89;
static constexpr uint8_t CODE_LEFT = 0xB4;
static constexpr uint8_t CODE_UP = 0xB5;
static constexpr uint8_t CODE_DOWN = 0xB6;
static constexpr uint8_t CODE_RIGHT = 0xB7;
static constexpr uint8_t CODE_INVALID = 0xFF;

struct ThinknodeM9KeyboardInternal {
    // The controller only reports presses, so the release of this key is reported after its press
    uint32_t pressed_key;
};

/** @return the codepoint of a key code of the controller, or 0 for keys without one */
static uint32_t to_codepoint(uint8_t code) {
    switch (code) {
        case CODE_BACKSPACE:
        case CODE_BACKSPACE_LONG:
            return CODEPOINT_BACKSPACE;
        case CODE_ENTER:
            return CODEPOINT_ENTER;
        case CODE_HOME:
            return CODEPOINT_ESCAPE;
        case CODE_LEFT:
            return CODEPOINT_ARROW_LEFT;
        case CODE_UP:
            return CODEPOINT_ARROW_UP;
        case CODE_DOWN:
            return CODEPOINT_ARROW_DOWN;
        case CODE_RIGHT:
            return CODEPOINT_ARROW_RIGHT;
        default:
            return (code >= 0x20 && code < 0x7F) ? code : 0;
    }
}

// region Shortcut keys

static constexpr const char* APP_ID_MESH = "tactility.mesh";
static constexpr const char* APP_ID_MAPS = "tactility.maps";

/** Runs on the file operations task, as starting an app can load it from a file */
static void start_app_if_not_running(void* context) {
    const auto* app_id = static_cast<const char*>(context);
    if (app_manager_is_running(app_id)) {
        return;
    }
    // Fails when the app isn't installed
    AppStartContext start_context;
    if (app_start_context_from_id(app_id, &start_context) == ERROR_NONE) {
        AppInstanceId instance_id = 0;
        app_start_with_context(&start_context, &instance_id);
    }
}

/** @return true when the code is a shortcut key, which starts its app */
static bool handle_shortcut(uint8_t code) {
    const char* app_id = nullptr;
    if (code == CODE_CHAT) {
        app_id = APP_ID_MESH;
    } else if (code == CODE_MAPS) {
        app_id = APP_ID_MAPS;
    } else {
        return false;
    }
    file_ops_queue(start_app_if_not_running, const_cast<char*>(app_id), nullptr);
    return true;
}

// endregion

// region Driver lifecycle

static error_t probe(Device* device) {
    return i2c_controller_has_device_at_address(device_get_parent(device), GET_CONFIG(device)->address, I2C_TIMEOUT);
}

static error_t start(Device* device) {
    auto* parent = device_get_parent(device);
    check(device_get_type(parent) == &I2C_CONTROLLER_TYPE);

    const uint8_t long_press[] = { LONG_PRESS_MS >> 8, LONG_PRESS_MS & 0xFF };
    if (i2c_controller_write_register(parent, GET_CONFIG(device)->address, REGISTER_LONG_PRESS, long_press, sizeof(long_press), I2C_TIMEOUT) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }

    auto* internal = static_cast<ThinknodeM9KeyboardInternal*>(calloc(1, sizeof(ThinknodeM9KeyboardInternal)));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    free(device_get_driver_data(device));
    return ERROR_NONE;
}

// endregion

// region KeyboardApi

/**
 * The controller holds the code of the last pressed key until it is read.
 * Its interrupt output isn't raised for every key, so the register is polled.
 */
static error_t read_key(Device* device, KeyboardKeyData* data) {
    auto* internal = static_cast<ThinknodeM9KeyboardInternal*>(device_get_driver_data(device));
    data->key = 0;
    data->pressed = false;
    data->continue_reading = false;

    if (internal->pressed_key != 0) {
        data->key = internal->pressed_key;
        internal->pressed_key = 0;
        return ERROR_NONE;
    }

    uint8_t code = CODE_NONE;
    if (i2c_controller_read_register(device_get_parent(device), GET_CONFIG(device)->address, REGISTER_KEY, &code, 1, I2C_TIMEOUT) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }
    if (code == CODE_NONE || code == CODE_INVALID || handle_shortcut(code)) {
        return ERROR_NONE;
    }

    const uint32_t key = to_codepoint(code);
    if (key != 0) {
        internal->pressed_key = key;
        data->key = key;
        data->pressed = true;
        data->continue_reading = true;
    }
    return ERROR_NONE;
}

// endregion

static const KeyboardApi thinknode_m9_keyboard_api = {
    .capabilities = 0,
    .read_key = read_key,
    .get_backlight = nullptr,
};

extern "C" {

Driver thinknode_m9_keyboard_driver = {
    .name = "thinknode_m9_keyboard",
    .compatible = (const char*[]) { "elecrow,thinknode-m9-keyboard", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = probe,
    .api = &thinknode_m9_keyboard_api,
    .device_type = &KEYBOARD_TYPE,
    .internal = nullptr
};

}
