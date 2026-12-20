// SPDX-License-Identifier: Apache-2.0
#include <sdl/sdl_gamepad.h>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gamepad.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>

#include <SDL2/SDL.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#define TAG "sdl_gamepad"

// The SDL main thread isn't a FreeRTOS task, so it can't use kernel mutexes or devices.
// It keeps the state of each controller in a slot, and a kernel thread applies the slots to the gamepad devices.

namespace {

constexpr size_t NAME_SIZE = 16;
constexpr size_t CONTROLLER_NAME_SIZE = 48;
constexpr size_t MAX_CONTROLLERS = 8;
constexpr size_t MAX_RUMBLE_REQUESTS = 16;
constexpr uint32_t THREAD_INTERVAL_MS = 4;
constexpr size_t THREAD_STACK_SIZE = 4096;

struct Slot {
    // -1 when no controller is open in the slot
    SDL_JoystickID id = -1;
    GamepadInfo info = {};
    bool rumble = false;
    char name[CONTROLLER_NAME_SIZE] = {};
    GamepadState state = {};
    // The buttons that were pressed since the kernel thread last read the slot, so it also sees short presses
    uint32_t pressed = 0;
};

struct RumbleRequest {
    SDL_JoystickID id;
    uint16_t low_frequency;
    uint16_t high_frequency;
    uint32_t duration_ms;
};

// Shared by the SDL main thread and the kernel thread, guarded by mutex
struct Bridge {
    std::mutex mutex;
    Slot slots[MAX_CONTROLLERS];
    tt::std::vector<RumbleRequest> rumble_requests;
};

Bridge& bridge() {
    static Bridge* instance = tt::newObject<Bridge>();
    check(instance != nullptr);
    return *instance;
}

std::atomic<bool> enabled {false};

// Only used on the SDL main thread
bool subsystem_open = false;
SDL_GameController* controllers[MAX_CONTROLLERS] = {};

struct SdlGamepad {
    Device device = {};
    char name[NAME_SIZE] = {};
    SDL_JoystickID id = -1;
    GamepadInfo info = {};
    bool rumble = false;
    Mutex mutex = {};
    GamepadState state = {};
};

// Only used on the kernel thread, and by start and stop of the host device
struct Host {
    Device* device = nullptr;
    Thread* thread = nullptr;
    std::atomic<bool> running {false};
    // The gamepad of each slot
    SdlGamepad* gamepads[MAX_CONTROLLERS] = {};
    // Disconnected gamepads that still have references, removed once they are released
    tt::std::vector<SdlGamepad*> removing;
    uint32_t next_index = 0;
};

Host* host = nullptr;

// region SDL main thread

/** @return the slot of the controller, or nullptr. The caller holds the bridge mutex. */
Slot* find_slot(Bridge& shared, SDL_JoystickID id) {
    for (auto& slot : shared.slots) {
        if (slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

SDL_GameController* find_controller(SDL_JoystickID id) {
    for (auto* controller : controllers) {
        if (controller != nullptr && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller)) == id) {
            return controller;
        }
    }
    return nullptr;
}

void open_controller(int joystick_index) {
    if (!SDL_IsGameController(joystick_index)) {
        return;
    }
    size_t index = 0;
    while (index < MAX_CONTROLLERS && controllers[index] != nullptr) {
        index++;
    }
    if (index == MAX_CONTROLLERS) {
        return;
    }
    SDL_GameController* controller = SDL_GameControllerOpen(joystick_index);
    if (controller == nullptr) {
        return;
    }
    controllers[index] = controller;

    // SDL's button and axis order is the one of GamepadButton and GamepadAxis
    static_assert(SDL_CONTROLLER_BUTTON_MAX <= GAMEPAD_BUTTON_MAX);
    static_assert(SDL_CONTROLLER_AXIS_MAX <= GAMEPAD_AXIS_MAX);
    Slot slot;
    slot.id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
    for (int button = 0; button < SDL_CONTROLLER_BUTTON_MAX; button++) {
        const auto sdl_button = static_cast<SDL_GameControllerButton>(button);
        if (SDL_GameControllerHasButton(controller, sdl_button)) {
            slot.info.buttons |= 1UL << button;
        }
        if (SDL_GameControllerGetButton(controller, sdl_button) != 0) {
            slot.state.buttons |= 1UL << button;
        }
    }
    for (int axis = 0; axis < SDL_CONTROLLER_AXIS_MAX; axis++) {
        const auto sdl_axis = static_cast<SDL_GameControllerAxis>(axis);
        if (SDL_GameControllerHasAxis(controller, sdl_axis)) {
            slot.info.axes |= 1U << axis;
            slot.state.axes[axis] = SDL_GameControllerGetAxis(controller, sdl_axis);
        }
    }
    slot.rumble = SDL_GameControllerHasRumble(controller);
    const char* name = SDL_GameControllerName(controller);
    snprintf(slot.name, sizeof(slot.name), "%s", name != nullptr ? name : "unknown");

    auto& shared = bridge();
    std::lock_guard<std::mutex> lock(shared.mutex);
    shared.slots[index] = slot;
}

void close_controller(SDL_JoystickID id) {
    for (size_t index = 0; index < MAX_CONTROLLERS; index++) {
        auto*& controller = controllers[index];
        if (controller != nullptr && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller)) == id) {
            SDL_GameControllerClose(controller);
            controller = nullptr;
            auto& shared = bridge();
            std::lock_guard<std::mutex> lock(shared.mutex);
            shared.slots[index] = Slot {};
            return;
        }
    }
}

void set_button(SDL_JoystickID id, uint8_t button, bool pressed) {
    auto& shared = bridge();
    std::lock_guard<std::mutex> lock(shared.mutex);
    if (Slot* slot = find_slot(shared, id)) {
        if (pressed) {
            slot->state.buttons |= 1UL << button;
            slot->pressed |= 1UL << button;
        } else {
            slot->state.buttons &= ~(1UL << button);
        }
    }
}

void set_axis(SDL_JoystickID id, uint8_t axis, int16_t value) {
    auto& shared = bridge();
    std::lock_guard<std::mutex> lock(shared.mutex);
    if (Slot* slot = find_slot(shared, id)) {
        slot->state.axes[axis] = value;
    }
}

// endregion

// region Kernel thread

void delete_gamepad(SdlGamepad* gamepad) {
    mutex_destruct(&gamepad->mutex);
    tt::deleteObject(gamepad);
}

/** @return true when the device is gone, false when it still has references */
bool try_remove_device(SdlGamepad* gamepad) {
    if (device_is_added(&gamepad->device)) {
        error_t error = device_stop(&gamepad->device);
        if (error == ERROR_NONE) {
            error = device_remove(&gamepad->device);
        }
        if (error != ERROR_NONE) {
            return false;
        }
    }
    return device_destruct(&gamepad->device) == ERROR_NONE;
}

void retry_removals() {
    std::erase_if(host->removing, [](SdlGamepad* gamepad) {
        if (!try_remove_device(gamepad)) {
            return false;
        }
        delete_gamepad(gamepad);
        return true;
    });
}

extern "C" Driver sdl_gamepad_driver;

SdlGamepad* add_gamepad(const Slot& slot) {
    auto* gamepad = tt::newObject<SdlGamepad>();
    if (gamepad == nullptr) {
        LOG_E(TAG, "Out of memory");
        return nullptr;
    }
    mutex_construct(&gamepad->mutex);
    gamepad->id = slot.id;
    gamepad->info = slot.info;
    gamepad->rumble = slot.rumble;
    // Controls that are held when it connects are held from the start
    gamepad->state = slot.state;
    snprintf(gamepad->name, sizeof(gamepad->name), "gamepad%lu", static_cast<unsigned long>(host->next_index++));
    gamepad->device.name = gamepad->name;

    error_t error = device_construct(&gamepad->device);
    if (error == ERROR_NONE) {
        device_set_driver_data(&gamepad->device, gamepad);
        device_set_parent(&gamepad->device, host->device);
        device_set_driver(&gamepad->device, &sdl_gamepad_driver);
        error = device_add(&gamepad->device);
        if (error == ERROR_NONE) {
            error = device_start(&gamepad->device);
            if (error != ERROR_NONE) {
                device_remove(&gamepad->device);
            }
        }
        if (error != ERROR_NONE) {
            device_destruct(&gamepad->device);
        }
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to add %s: %s", gamepad->name, error_to_string(error));
        delete_gamepad(gamepad);
        return nullptr;
    }
    LOG_I(TAG, "%s connected as %s", slot.name, gamepad->name);
    return gamepad;
}

void remove_gamepad(SdlGamepad* gamepad) {
    // Subscribers get the releases of the controls that were held
    mutex_lock(&gamepad->mutex);
    const GamepadState previous = gamepad->state;
    gamepad->state = {};
    mutex_unlock(&gamepad->mutex);
    const GamepadState released = {};
    gamepad_publish(&gamepad->device, &previous, &released);

    LOG_I(TAG, "%s disconnected", gamepad->name);
    if (try_remove_device(gamepad)) {
        delete_gamepad(gamepad);
    } else {
        host->removing.push_back(gamepad);
    }
}

void publish_state(SdlGamepad* gamepad, const GamepadState& next) {
    mutex_lock(&gamepad->mutex);
    const GamepadState previous = gamepad->state;
    gamepad->state = next;
    mutex_unlock(&gamepad->mutex);
    gamepad_publish(&gamepad->device, &previous, &next);
}

void apply_slots() {
    Slot slots[MAX_CONTROLLERS];
    {
        auto& shared = bridge();
        std::lock_guard<std::mutex> lock(shared.mutex);
        for (size_t i = 0; i < MAX_CONTROLLERS; i++) {
            slots[i] = shared.slots[i];
            shared.slots[i].pressed = 0;
        }
    }
    for (size_t i = 0; i < MAX_CONTROLLERS; i++) {
        const Slot& slot = slots[i];
        SdlGamepad*& gamepad = host->gamepads[i];
        if (gamepad != nullptr && gamepad->id != slot.id) {
            remove_gamepad(gamepad);
            gamepad = nullptr;
        }
        if (slot.id < 0) {
            continue;
        }
        if (gamepad == nullptr) {
            gamepad = add_gamepad(slot);
            continue;
        }
        // A button that was pressed and released again since the last run is published as a press first
        const uint32_t short_presses = slot.pressed & ~slot.state.buttons;
        if (short_presses != 0) {
            GamepadState pressed = slot.state;
            pressed.buttons |= short_presses;
            publish_state(gamepad, pressed);
        }
        publish_state(gamepad, slot.state);
    }
}

int32_t thread_main(void* /*context*/) {
    while (host->running.load()) {
        apply_slots();
        retry_removals();
        delay_millis(THREAD_INTERVAL_MS);
    }
    return 0;
}

// endregion

// region Gamepad driver

SdlGamepad* get_gamepad(Device* device) {
    return static_cast<SdlGamepad*>(device_get_driver_data(device));
}

error_t get_info(Device* device, GamepadInfo* out_info) {
    *out_info = get_gamepad(device)->info;
    return ERROR_NONE;
}

error_t get_state(Device* device, GamepadState* out_state) {
    auto* gamepad = get_gamepad(device);
    mutex_lock(&gamepad->mutex);
    *out_state = gamepad->state;
    mutex_unlock(&gamepad->mutex);
    return ERROR_NONE;
}

error_t set_rumble(Device* device, uint16_t low_frequency, uint16_t high_frequency, uint32_t duration_ms) {
    auto* gamepad = get_gamepad(device);
    if (!gamepad->rumble) {
        return ERROR_NOT_SUPPORTED;
    }
    auto& shared = bridge();
    std::lock_guard<std::mutex> lock(shared.mutex);
    if (shared.rumble_requests.size() >= MAX_RUMBLE_REQUESTS) {
        return ERROR_RESOURCE;
    }
    shared.rumble_requests.push_back({ gamepad->id, low_frequency, high_frequency, duration_ms });
    return ERROR_NONE;
}

const GamepadApi GAMEPAD_API = {
    .get_info = get_info,
    .get_state = get_state,
    .set_rumble = set_rumble,
};

// endregion

// region Host driver

error_t start_host(Device* device) {
    host = tt::newObject<Host>();
    if (host == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    host->device = device;
    host->running = true;
    {
        // Requests for a host that ran before
        auto& shared = bridge();
        std::lock_guard<std::mutex> lock(shared.mutex);
        shared.rumble_requests.clear();
    }
    host->thread = thread_alloc_full("sdl_gamepad", THREAD_STACK_SIZE, thread_main, nullptr, tskNO_AFFINITY);
    if (host->thread == nullptr || thread_start(host->thread) != ERROR_NONE) {
        if (host->thread != nullptr) {
            thread_free(host->thread);
        }
        tt::deleteObject(host);
        host = nullptr;
        return ERROR_RESOURCE;
    }
    enabled = true;
    return ERROR_NONE;
}

// Called again after ERROR_RESOURCE_BUSY, once the references are released
error_t stop_host(Device* /*device*/) {
    enabled = false;
    if (host->thread != nullptr) {
        host->running = false;
        thread_join(host->thread, portMAX_DELAY, pdMS_TO_TICKS(THREAD_INTERVAL_MS));
        thread_free(host->thread);
        host->thread = nullptr;
    }
    for (auto*& gamepad : host->gamepads) {
        if (gamepad != nullptr) {
            remove_gamepad(gamepad);
            gamepad = nullptr;
        }
    }
    retry_removals();
    if (!host->removing.empty()) {
        LOG_E(TAG, "Gamepads are still in use");
        return ERROR_RESOURCE_BUSY;
    }
    tt::deleteObject(host);
    host = nullptr;
    return ERROR_NONE;
}

// endregion

} // namespace

extern "C" {

void sdl_gamepad_pump() {
    if (!enabled.load()) {
        return;
    }
    if (!subsystem_open) {
        // A controller also works while the window doesn't have the focus, e.g. while a terminal has it
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        // SDL_CONTROLLERDEVICEADDED follows for every connected controller
        subsystem_open = SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0;
        if (!subsystem_open) {
            return;
        }
    }
    tt::std::vector<RumbleRequest> requests;
    {
        auto& shared = bridge();
        std::lock_guard<std::mutex> lock(shared.mutex);
        requests.swap(shared.rumble_requests);
    }
    for (const auto& request : requests) {
        if (auto* controller = find_controller(request.id)) {
            SDL_GameControllerRumble(controller, request.low_frequency, request.high_frequency, request.duration_ms);
        }
    }
}

void sdl_gamepad_handle_event(const SDL_Event* event) {
    switch (event->type) {
        case SDL_CONTROLLERDEVICEADDED:
            open_controller(event->cdevice.which);
            break;
        case SDL_CONTROLLERDEVICEREMOVED:
            close_controller(event->cdevice.which);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            if (event->cbutton.button < SDL_CONTROLLER_BUTTON_MAX) {
                set_button(event->cbutton.which, event->cbutton.button, event->cbutton.state == SDL_PRESSED);
            }
            break;
        case SDL_CONTROLLERAXISMOTION:
            if (event->caxis.axis < SDL_CONTROLLER_AXIS_MAX) {
                set_axis(event->caxis.which, event->caxis.axis, event->caxis.value);
            }
            break;
        default:
            break;
    }
}

Driver sdl_gamepad_driver = {
    .name = "sdl-gamepad",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &GAMEPAD_API,
    .device_type = &GAMEPAD_TYPE,
    .internal = nullptr,
};

Driver sdl_gamepads_driver = {
    .name = "sdl-gamepads",
    .compatible = (const char*[]) { "tactility,sdl-gamepads", nullptr },
    .start_device = start_host,
    .stop_device = stop_host,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

}
