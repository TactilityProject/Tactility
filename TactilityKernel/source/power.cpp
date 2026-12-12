// SPDX-License-Identifier: Apache-2.0
#include <tactility/power.h>
#include <tactility/power_internal.h>

#include <tactility/device.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/drivers/sleep_controller.h>
#include <tactility/log.h>
#include <tactility/system_event.h>

#include <atomic>
#include <vector>

#define TAG "power"

namespace {

std::atomic<void (*)(void)> fallback_restart_function { nullptr };
std::atomic<bool> request_in_progress { false };

/** Devices of one type that can perform an action, each with a reference that release_devices() puts */
struct DeviceList {
    const DeviceType* type;
    PowerAction action;
    std::vector<Device*> devices;
};

bool supports_action(const DeviceList& list, Device* device) {
    if (list.type == &POWER_CONTROLLER_TYPE) {
        return power_controller_supports(device, list.action);
    }
    if (list.type == &POWER_SUPPLY_TYPE) {
        // Calls through the api, as power_supply_supports_power_off() is deprecated
        return static_cast<const PowerSupplyApi*>(device_get_driver(device)->api)->supports_power_off(device);
    }
    return true;
}

/** Takes a reference to every device of the type while the device list is locked, then keeps the ready ones that support the action */
void collect_devices(DeviceList& list) {
    std::vector<Device*> candidates;
    device_for_each_of_type(list.type, &candidates, [](Device* device, void* context) {
        if (device_get(device) == ERROR_NONE) {
            static_cast<std::vector<Device*>*>(context)->push_back(device);
        }
        return true;
    });
    for (auto* device : candidates) {
        if (device_is_ready(device) && supports_action(list, device)) {
            list.devices.push_back(device);
        } else {
            device_put(device);
        }
    }
}

void release_devices(DeviceList& list) {
    for (auto* device : list.devices) {
        device_put(device);
    }
    list.devices.clear();
}

/** The device type of the deprecated drivers that can perform the action */
const DeviceType* get_fallback_type(PowerAction action) {
    switch (action) {
        case POWER_ACTION_POWER_OFF:
            return &POWER_SUPPLY_TYPE;
        case POWER_ACTION_DEEP_SLEEP:
            return &SLEEP_CONTROLLER_TYPE;
        default:
            return nullptr;
    }
}

DeviceList collect(const DeviceType* type, PowerAction action) {
    DeviceList list { .type = type, .action = action, .devices = {} };
    if (type != nullptr) {
        collect_devices(list);
    }
    return list;
}

bool has_devices(const DeviceType* type, PowerAction action) {
    auto list = collect(type, action);
    const bool found = !list.devices.empty();
    release_devices(list);
    return found;
}

error_t request_with_device(const DeviceList& list, Device* device, uint32_t wake_after_ms) {
    if (list.type == &POWER_CONTROLLER_TYPE) {
        return power_controller_request(device, list.action, wake_after_ms);
    }
    if (list.type == &POWER_SUPPLY_TYPE) {
        return static_cast<const PowerSupplyApi*>(device_get_driver(device)->api)->power_off(device);
    }
    return static_cast<const SleepControllerApi*>(device_get_driver(device)->api)->deep_sleep(device);
}

/** Tries the devices in order until one succeeds. A device that stopped since it was collected is skipped. */
error_t request_with_devices(const DeviceList& list, uint32_t wake_after_ms) {
    error_t result = ERROR_NOT_SUPPORTED;
    for (auto* device : list.devices) {
        if (!device_is_ready(device)) {
            continue;
        }
        result = request_with_device(list, device, wake_after_ms);
        if (result == ERROR_NONE) {
            break;
        }
        LOG_E(TAG, "Action %d failed for %s: %s", static_cast<int>(list.action), device->name, error_to_string(result));
    }
    return result;
}

error_t emit(SystemEventType type, PowerAction action) {
    const PowerEvent event { .action = action };
    return system_event_emit(type, &event, sizeof(event));
}

/** Drivers that didn't get to prepare must not lose power, so the action isn't performed when an event can't be delivered */
error_t emit_prepare(PowerAction action) {
    error_t error = emit(KERNEL_EVENT_POWER_PREPARE, action);
    if (error != ERROR_NONE) {
        // Subscribers that poll can have received the event
        emit(KERNEL_EVENT_POWER_RESUMED, action);
        return error;
    }
    if (action == POWER_ACTION_DEEP_SLEEP) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        error = system_event_emit(KERNEL_EVENT_DEEP_SLEEP_PREPARE, nullptr, 0);
#pragma GCC diagnostic pop
        if (error != ERROR_NONE) {
            emit(KERNEL_EVENT_POWER_RESUMED, action);
        }
    }
    return error;
}

error_t perform(PowerAction action, uint32_t wake_after_ms) {
    auto controllers = collect(&POWER_CONTROLLER_TYPE, action);
    // Sleep controllers can't wake on a timer
    const bool fallback_can_wake = wake_after_ms == 0 || action != POWER_ACTION_DEEP_SLEEP;
    auto fallbacks = collect(fallback_can_wake ? get_fallback_type(action) : nullptr, action);
    auto* restart_function = action == POWER_ACTION_RESTART ? fallback_restart_function.load() : nullptr;
    if (controllers.devices.empty() && fallbacks.devices.empty() && restart_function == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    const error_t prepare_error = emit_prepare(action);
    if (prepare_error != ERROR_NONE) {
        LOG_E(TAG, "Failed to prepare action %d: %s", static_cast<int>(action), error_to_string(prepare_error));
        release_devices(controllers);
        release_devices(fallbacks);
        return prepare_error;
    }

    error_t result = request_with_devices(controllers, wake_after_ms);
    if (result != ERROR_NONE && !fallbacks.devices.empty()) {
        result = request_with_devices(fallbacks, wake_after_ms);
    }
    if (result != ERROR_NONE && restart_function != nullptr) {
        restart_function();
        result = ERROR_NONE;
    }
    release_devices(controllers);
    release_devices(fallbacks);

    // Drivers that prepared for an action that failed restore their state on this event too
    if (result != ERROR_NONE || action == POWER_ACTION_SUSPEND || action == POWER_ACTION_LIGHT_SLEEP) {
        emit(KERNEL_EVENT_POWER_RESUMED, action);
    }
    return result;
}

} // namespace

extern "C" {

void power_set_fallback_restart_function(void (*function)(void)) {
    fallback_restart_function = function;
}

bool power_has_fallback_restart_function(void) {
    return fallback_restart_function.load() != nullptr;
}

bool power_is_supported(PowerAction action) {
    if (has_devices(&POWER_CONTROLLER_TYPE, action)) {
        return true;
    }
    if (action == POWER_ACTION_RESTART && power_has_fallback_restart_function()) {
        return true;
    }
    return has_devices(get_fallback_type(action), action);
}

error_t power_request(PowerAction action, uint32_t wake_after_ms) {
    if (request_in_progress.exchange(true)) {
        return ERROR_RESOURCE_BUSY;
    }
    const error_t result = perform(action, wake_after_ms);
    request_in_progress.store(false);
    return result;
}

}
