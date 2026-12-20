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
// It queues the controller events, and a kernel thread applies them to the gamepad devices.

namespace {

constexpr size_t NAME_SIZE = 16;
constexpr size_t CONTROLLER_NAME_SIZE = 48;
constexpr size_t MAX_CONTROLLERS = 8;
// Enough for the axis motion of all controllers between two runs of the kernel thread
constexpr size_t MAX_QUEUED_EVENTS = 256;
constexpr uint32_t THREAD_INTERVAL_MS = 4;
constexpr size_t THREAD_STACK_SIZE = 4096;

enum class RawEventType : uint8_t {
    Added,
    Removed,
    Button,
    Axis,
};

struct RawEvent {
    RawEventType type;
    SDL_JoystickID id;
    uint8_t index;
    int16_t value;
    GamepadInfo info;
    bool rumble;
    char name[CONTROLLER_NAME_SIZE];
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
    tt::std::vector<RawEvent> events;
    tt::std::vector<RumbleRequest> rumble_requests;
    bool dropped_events = false;
};

Bridge& bridge() {
    static Bridge* instance = tt::newObject<Bridge>();
    check(instance != nullptr);
    return *instance;
}

std::atomic<bool> enabled {false};
// Counts the starts of the host, so the SDL main thread reports the open controllers to each one
std::atomic<uint32_t> host_generation {0};

// Only used on the SDL main thread
bool subsystem_open = false;
// The host generation that the open controllers were reported to
uint32_t reported_generation = 0;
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
    tt::std::vector<SdlGamepad*> gamepads;
    // Disconnected gamepads that still have references, removed once they are released
    tt::std::vector<SdlGamepad*> removing;
    uint32_t next_index = 0;
};

Host* host = nullptr;

void queue_event(const RawEvent& event) {
    if (!enabled.load()) {
        return;
    }
    auto& shared = bridge();
    std::lock_guard<std::mutex> lock(shared.mutex);
    if (shared.events.size() >= MAX_QUEUED_EVENTS) {
        shared.dropped_events = true;
        return;
    }
    shared.events.push_back(event);
}

// region SDL main thread

void report_controller(SDL_GameController* controller);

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
    SDL_GameController** slot = nullptr;
    for (auto& controller : controllers) {
        if (controller == nullptr) {
            slot = &controller;
            break;
        }
    }
    if (slot == nullptr) {
        return;
    }
    SDL_GameController* controller = SDL_GameControllerOpen(joystick_index);
    if (controller == nullptr) {
        return;
    }
    *slot = controller;
    report_controller(controller);
}

void report_controller(SDL_GameController* controller) {
    // SDL's button and axis order is the one of GamepadButton and GamepadAxis
    static_assert(SDL_CONTROLLER_BUTTON_MAX <= GAMEPAD_BUTTON_MAX);
    static_assert(SDL_CONTROLLER_AXIS_MAX <= GAMEPAD_AXIS_MAX);
    RawEvent event = {};
    event.type = RawEventType::Added;
    event.id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
    for (int button = 0; button < SDL_CONTROLLER_BUTTON_MAX; button++) {
        if (SDL_GameControllerHasButton(controller, static_cast<SDL_GameControllerButton>(button))) {
            event.info.buttons |= 1UL << button;
        }
    }
    for (int axis = 0; axis < SDL_CONTROLLER_AXIS_MAX; axis++) {
        if (SDL_GameControllerHasAxis(controller, static_cast<SDL_GameControllerAxis>(axis))) {
            event.info.axes |= 1U << axis;
        }
    }
    event.rumble = SDL_GameControllerHasRumble(controller);
    const char* name = SDL_GameControllerName(controller);
    snprintf(event.name, sizeof(event.name), "%s", name != nullptr ? name : "unknown");
    queue_event(event);
}

void close_controller(SDL_JoystickID id) {
    for (auto& controller : controllers) {
        if (controller != nullptr && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller)) == id) {
            SDL_GameControllerClose(controller);
            controller = nullptr;
            RawEvent event = {};
            event.type = RawEventType::Removed;
            event.id = id;
            queue_event(event);
            return;
        }
    }
}

// endregion

// region Kernel thread

SdlGamepad* find_gamepad(SDL_JoystickID id) {
    for (auto* gamepad : host->gamepads) {
        if (gamepad->id == id) {
            return gamepad;
        }
    }
    return nullptr;
}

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

extern "C" Driver sdl_gamepad_driver;

void add_gamepad(const RawEvent& event) {
    auto* gamepad = tt::newObject<SdlGamepad>();
    if (gamepad == nullptr) {
        LOG_E(TAG, "Out of memory");
        return;
    }
    mutex_construct(&gamepad->mutex);
    gamepad->id = event.id;
    gamepad->info = event.info;
    gamepad->rumble = event.rumble;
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
        return;
    }
    host->gamepads.push_back(gamepad);
    LOG_I(TAG, "%s connected as %s", event.name, gamepad->name);
}

void remove_gamepad(SdlGamepad* gamepad) {
    // Subscribers get the releases of the controls that were held
    mutex_lock(&gamepad->mutex);
    const GamepadState previous = gamepad->state;
    gamepad->state = {};
    mutex_unlock(&gamepad->mutex);
    const GamepadState released = {};
    gamepad_publish(&gamepad->device, &previous, &released);

    std::erase(host->gamepads, gamepad);
    LOG_I(TAG, "%s disconnected", gamepad->name);
    if (try_remove_device(gamepad)) {
        delete_gamepad(gamepad);
    } else {
        host->removing.push_back(gamepad);
    }
}

void apply_event(const RawEvent& event) {
    if (event.type == RawEventType::Added) {
        add_gamepad(event);
        return;
    }
    SdlGamepad* gamepad = find_gamepad(event.id);
    if (gamepad == nullptr) {
        return;
    }
    if (event.type == RawEventType::Removed) {
        remove_gamepad(gamepad);
        return;
    }

    mutex_lock(&gamepad->mutex);
    const GamepadState previous = gamepad->state;
    if (event.type == RawEventType::Button) {
        if (event.value != 0) {
            gamepad->state.buttons |= 1UL << event.index;
        } else {
            gamepad->state.buttons &= ~(1UL << event.index);
        }
    } else {
        gamepad->state.axes[event.index] = event.value;
    }
    const GamepadState current = gamepad->state;
    mutex_unlock(&gamepad->mutex);
    gamepad_publish(&gamepad->device, &previous, &current);
}

int32_t thread_main(void* /*context*/) {
    tt::std::vector<RawEvent> events;
    while (host->running.load()) {
        bool dropped;
        {
            auto& shared = bridge();
            std::lock_guard<std::mutex> lock(shared.mutex);
            events.swap(shared.events);
            dropped = shared.dropped_events;
            shared.dropped_events = false;
        }
        if (dropped) {
            LOG_W(TAG, "Controller events were dropped");
        }
        for (const auto& event : events) {
            apply_event(event);
        }
        events.clear();
        std::erase_if(host->removing, [](SdlGamepad* gamepad) {
            if (!try_remove_device(gamepad)) {
                return false;
            }
            delete_gamepad(gamepad);
            return true;
        });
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
        // Events of a host that ran before
        auto& shared = bridge();
        std::lock_guard<std::mutex> lock(shared.mutex);
        shared.events.clear();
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
    host_generation++;
    enabled = true;
    return ERROR_NONE;
}

error_t stop_host(Device* /*device*/) {
    enabled = false;
    host->running = false;
    thread_join(host->thread, portMAX_DELAY, pdMS_TO_TICKS(THREAD_INTERVAL_MS));
    thread_free(host->thread);
    while (!host->gamepads.empty()) {
        remove_gamepad(host->gamepads.back());
    }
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
        reported_generation = host_generation.load();
    }
    // The controllers stay open while the host is stopped
    const uint32_t generation = host_generation.load();
    if (reported_generation != generation) {
        for (auto* controller : controllers) {
            if (controller != nullptr) {
                report_controller(controller);
            }
        }
        reported_generation = generation;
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
                RawEvent raw = {};
                raw.type = RawEventType::Button;
                raw.id = event->cbutton.which;
                raw.index = event->cbutton.button;
                raw.value = event->cbutton.state == SDL_PRESSED ? 1 : 0;
                queue_event(raw);
            }
            break;
        case SDL_CONTROLLERAXISMOTION:
            if (event->caxis.axis < SDL_CONTROLLER_AXIS_MAX) {
                RawEvent raw = {};
                raw.type = RawEventType::Axis;
                raw.id = event->caxis.which;
                raw.index = event->caxis.axis;
                raw.value = event->caxis.value;
                queue_event(raw);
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
