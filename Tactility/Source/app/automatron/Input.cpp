// SPDX-License-Identifier: GPL-3.0-or-later
#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_AUTOMATRON_ENABLED

#include <Tactility/app/automatron/Input.h>

#include <tactility/Memory.hpp>
#include <tactility/check.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/touch.h>
#include <tactility/freertos/semphr.h>
#include <tactility/log.h>

#include <atomic>
#include <cstdio>

namespace tt::app::automatron {

namespace {

constexpr auto* TAG = "Automatron";
constexpr size_t KEY_QUEUE_CAPACITY = 64;
constexpr size_t DEVICE_NAME_SIZE = 24;

::std::atomic<uint32_t> nextDeviceIndex { 0 };

// Owns the keyboard device
Input* sharedKeyboard = nullptr;

// Inputs of ended sessions whose devices were still in use. They are freed on a later attempt.
Input* pendingInputs = nullptr;

/** Guards the initialization and the pending inputs */
SemaphoreHandle_t stateMutex() {
    static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    check(mutex != nullptr);
    return mutex;
}

}

struct Input {
    SemaphoreHandle_t mutex = nullptr;

    Device touch {};
    bool touchCreated = false;
    char touchName[DEVICE_NAME_SIZE] {};
    bool touchPressed = false;
    uint16_t touchX = 0;
    uint16_t touchY = 0;

    Device keyboard {};
    bool keyboardCreated = false;
    char keyboardName[DEVICE_NAME_SIZE] {};
    KeyboardKeyData keys[KEY_QUEUE_CAPACITY] {};
    size_t keyHead = 0;
    size_t keyCount = 0;
    // The key that the last read event pressed, 0 after a release
    uint32_t heldKey = 0;

    Input* nextPending = nullptr;
};

namespace {

Input* inputOf(Device* device) {
    return static_cast<Input*>(device_get_driver_data(device));
}

error_t keyboardReadKey(Device* device, KeyboardKeyData* data) {
    auto* input = inputOf(device);
    xSemaphoreTake(input->mutex, portMAX_DELAY);
    if (input->keyCount == 0) {
        *data = {};
    } else {
        *data = input->keys[input->keyHead];
        input->keyHead = (input->keyHead + 1) % KEY_QUEUE_CAPACITY;
        input->keyCount--;
        data->continue_reading = input->keyCount > 0;
        input->heldKey = data->pressed ? data->key : 0;
    }
    xSemaphoreGive(input->mutex);
    return ERROR_NONE;
}

const KeyboardApi keyboardApi = {
    .capabilities = 0,
    .read_key = keyboardReadKey,
    .get_backlight = nullptr,
};

const char* keyboardCompatible[] = { "tactility,automatron-keyboard", nullptr };

Driver keyboardDriver = {
    .name = "automatron_keyboard",
    .compatible = keyboardCompatible,
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &keyboardApi,
    .device_type = &KEYBOARD_TYPE,
    .watch = nullptr,
    .internal = nullptr,
};

error_t touchReadData(Device*, TickType_t) {
    return ERROR_NONE;
}

bool touchGetTouchedPoints(Device* device, uint16_t* x, uint16_t* y, uint16_t* strength, uint8_t* pointCount, uint8_t maxPointCount) {
    auto* input = inputOf(device);
    xSemaphoreTake(input->mutex, portMAX_DELAY);
    const bool pressed = input->touchPressed && maxPointCount > 0;
    if (pressed) {
        x[0] = input->touchX;
        y[0] = input->touchY;
        if (strength != nullptr) {
            strength[0] = 1;
        }
    }
    *pointCount = pressed ? 1 : 0;
    xSemaphoreGive(input->mutex);
    return pressed;
}

// Coordinates are already in the orientation of the unrotated display
error_t touchSetAxis(Device*, bool) {
    return ERROR_NONE;
}

error_t touchGetAxis(Device*, bool* value) {
    *value = false;
    return ERROR_NONE;
}

const TouchApi touchApi = {
    .enter_sleep = nullptr,
    .exit_sleep = nullptr,
    .read_data = touchReadData,
    .get_touched_points = touchGetTouchedPoints,
    .set_swap_xy = touchSetAxis,
    .get_swap_xy = touchGetAxis,
    .set_mirror_x = touchSetAxis,
    .get_mirror_x = touchGetAxis,
    .set_mirror_y = touchSetAxis,
    .get_mirror_y = touchGetAxis,
};

const char* touchCompatible[] = { "tactility,automatron-touch", nullptr };

Driver touchDriver = {
    .name = "automatron_touch",
    .compatible = touchCompatible,
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &touchApi,
    .device_type = &TOUCH_TYPE,
    .watch = nullptr,
    .internal = nullptr,
};

error_t createDevice(Input* input, Device* device, const char* name, Driver* driver) {
    *device = Device {};
    device->name = name;
    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_driver_data(device, input);
    device_set_driver(device, driver);
    device->flags |= DEVICE_FLAG_VIRTUAL | DEVICE_FLAG_DYNAMIC;
    error = device_add(device);
    if (error != ERROR_NONE) {
        device_destruct(device);
        return error;
    }
    error = device_start(device);
    if (error != ERROR_NONE) {
        device_remove(device);
        device_destruct(device);
        return error;
    }
    return ERROR_NONE;
}

/** Retries while another task stops the device or holds a reference, which LVGL does for a short while */
error_t retryBusy(error_t (*operation)(Device*), Device* device) {
    error_t error = ERROR_RESOURCE_BUSY;
    for (int attempt = 0; attempt < 100 && error == ERROR_RESOURCE_BUSY; attempt++) {
        if (attempt > 0) {
            delay_millis(10);
        }
        error = operation(device);
    }
    return error;
}

/** Continues where an earlier attempt stopped. @return false when the device can still use its driver data */
bool destroyDevice(Device* device) {
    error_t error = ERROR_NONE;
    if (device_is_added(device)) {
        error = retryBusy(device_stop, device);
        if (error == ERROR_NONE) {
            error = device_remove(device);
        }
    }
    if (error == ERROR_NONE && device_is_constructed(device)) {
        error = retryBusy(device_destruct, device);
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to remove %s: %s", device->name, error_to_string(error));
        return false;
    }
    return true;
}

/** @return false when a device can still use the input */
bool destroyDevices(Input* input) {
    if (input->touchCreated) {
        inputTouchSet(input, false, 0, 0);
        input->touchCreated = !destroyDevice(&input->touch);
    }
    if (input->keyboardCreated) {
        input->keyboardCreated = !destroyDevice(&input->keyboard);
    }
    return !input->touchCreated && !input->keyboardCreated;
}

void deleteInput(Input* input) {
    vSemaphoreDelete(input->mutex);
    deleteObject(input);
}

/** Frees the pending inputs whose devices can be removed now */
void freePendingInputs() {
    xSemaphoreTake(stateMutex(), portMAX_DELAY);
    Input** link = &pendingInputs;
    while (*link != nullptr) {
        Input* input = *link;
        if (destroyDevices(input)) {
            *link = input->nextPending;
            deleteInput(input);
        } else {
            link = &input->nextPending;
        }
    }
    xSemaphoreGive(stateMutex());
}

}

error_t inputInit() {
    xSemaphoreTake(stateMutex(), portMAX_DELAY);
    error_t error = ERROR_NONE;
    if (sharedKeyboard == nullptr) {
        Input* input = inputAlloc();
        error = input != nullptr ? driver_construct_add(&touchDriver) : ERROR_OUT_OF_MEMORY;
        if (error == ERROR_NONE) {
            error = driver_construct_add(&keyboardDriver);
            if (error != ERROR_NONE) {
                driver_remove_destruct(&touchDriver);
            }
        }
        if (error == ERROR_NONE) {
            sharedKeyboard = input;
        } else if (input != nullptr) {
            deleteInput(input);
        }
    }
    xSemaphoreGive(stateMutex());
    return error;
}

Input* inputKeyboard() {
    return sharedKeyboard;
}

Input* inputAlloc() {
    auto* input = newObject<Input>();
    if (input == nullptr) {
        return nullptr;
    }
    input->mutex = xSemaphoreCreateMutex();
    if (input->mutex == nullptr) {
        deleteObject(input);
        return nullptr;
    }
    return input;
}

void inputFree(Input* input) {
    freePendingInputs();
    if (destroyDevices(input)) {
        deleteInput(input);
        return;
    }
    // A device still reads from the input, so it stays allocated until a later attempt can remove the device
    xSemaphoreTake(stateMutex(), portMAX_DELAY);
    input->nextPending = pendingInputs;
    pendingInputs = input;
    xSemaphoreGive(stateMutex());
}

error_t inputEnsureTouch(Input* input) {
    if (input->touchCreated) {
        return ERROR_NONE;
    }
    snprintf(input->touchName, sizeof(input->touchName), "automatron_touch%u", static_cast<unsigned>(nextDeviceIndex++));
    const error_t error = createDevice(input, &input->touch, input->touchName, &touchDriver);
    input->touchCreated = error == ERROR_NONE;
    if (input->touchCreated) {
        // LVGL attaches the device from its device listener
        delay_millis(100);
    }
    return error;
}

error_t inputEnsureKeyboard(Input* input) {
    if (input->keyboardCreated) {
        return ERROR_NONE;
    }
    snprintf(input->keyboardName, sizeof(input->keyboardName), "automatron_keyboard%u", static_cast<unsigned>(nextDeviceIndex++));
    const error_t error = createDevice(input, &input->keyboard, input->keyboardName, &keyboardDriver);
    input->keyboardCreated = error == ERROR_NONE;
    if (input->keyboardCreated) {
        delay_millis(100);
    }
    return error;
}

void inputTouchSet(Input* input, bool pressed, int32_t x, int32_t y) {
    xSemaphoreTake(input->mutex, portMAX_DELAY);
    input->touchPressed = pressed;
    input->touchX = static_cast<uint16_t>(x < 0 ? 0 : x);
    input->touchY = static_cast<uint16_t>(y < 0 ? 0 : y);
    xSemaphoreGive(input->mutex);
}

bool inputKeyQueue(Input* input, uint32_t codepoint, bool pressed) {
    xSemaphoreTake(input->mutex, portMAX_DELAY);
    const bool queued = input->keyCount < KEY_QUEUE_CAPACITY;
    if (queued) {
        KeyboardKeyData data {};
        data.key = codepoint;
        data.pressed = pressed;
        input->keys[(input->keyHead + input->keyCount) % KEY_QUEUE_CAPACITY] = data;
        input->keyCount++;
    }
    xSemaphoreGive(input->mutex);
    return queued;
}

void inputKeysClear(Input* input) {
    xSemaphoreTake(input->mutex, portMAX_DELAY);
    input->keyHead = 0;
    input->keyCount = 0;
    if (input->heldKey != 0) {
        KeyboardKeyData data {};
        data.key = input->heldKey;
        data.pressed = false;
        input->keys[0] = data;
        input->keyCount = 1;
    }
    xSemaphoreGive(input->mutex);
}

bool inputKeysPending(Input* input) {
    xSemaphoreTake(input->mutex, portMAX_DELAY);
    const bool pending = input->keyCount > 0;
    xSemaphoreGive(input->mutex);
    return pending;
}

} // namespace tt::app::automatron

#endif
