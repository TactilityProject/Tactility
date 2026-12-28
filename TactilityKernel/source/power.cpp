// SPDX-License-Identifier: Apache-2.0
#include <tactility/power.h>

#include <tactility/device.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/log.h>
#include <tactility/system_event.h>

#include <atomic>
#include <vector>

#define TAG "power"

namespace {

std::atomic<bool> request_in_progress { false };

/** Power controllers that can perform an action, each with a reference that release_devices() puts */
struct DeviceList {
    PowerAction action;
    uint32_t wake_after_ms;
    std::vector<Device*> devices;
};

bool is_sleep(PowerAction action) {
    return action == POWER_ACTION_SUSPEND || action == POWER_ACTION_LIGHT_SLEEP || action == POWER_ACTION_DEEP_SLEEP;
}

/** A sleep needs a timer to end after a time, and another wake source to end without one */
bool can_wake(Device* device, PowerAction action, uint32_t wake_after_ms) {
    const uint32_t sources = power_controller_get_wake_sources(device, action);
    if (wake_after_ms != 0) {
        return (sources & POWER_WAKE_SOURCE_TIMER) != 0;
    }
    return (sources & ~static_cast<uint32_t>(POWER_WAKE_SOURCE_TIMER)) != 0;
}

bool supports_action(const DeviceList& list, Device* device) {
    return power_controller_supports(device, list.action) &&
        (!is_sleep(list.action) || can_wake(device, list.action, list.wake_after_ms));
}

/** Takes a reference to every power controller while the device list is locked */
std::vector<Device*> get_controllers() {
    std::vector<Device*> devices;
    device_for_each_of_type(&POWER_CONTROLLER_TYPE, &devices, [](Device* device, void* context) {
        if (device_get(device) == ERROR_NONE) {
            static_cast<std::vector<Device*>*>(context)->push_back(device);
        }
        return true;
    });
    return devices;
}

/** Collects the ready power controllers that support the action */
DeviceList collect(PowerAction action, uint32_t wake_after_ms) {
    DeviceList list { .action = action, .wake_after_ms = wake_after_ms, .devices = {} };
    for (auto* device : get_controllers()) {
        if (device_is_ready(device) && supports_action(list, device)) {
            list.devices.push_back(device);
        } else {
            device_put(device);
        }
    }
    return list;
}

void release_devices(DeviceList& list) {
    for (auto* device : list.devices) {
        device_put(device);
    }
    list.devices.clear();
}

/** Tries the devices in order until one succeeds. A device that stopped since it was collected is skipped. */
error_t request_with_devices(const DeviceList& list) {
    error_t result = ERROR_NOT_SUPPORTED;
    for (auto* device : list.devices) {
        if (!device_is_ready(device)) {
            continue;
        }
        result = power_controller_request(device, list.action, list.wake_after_ms);
        if (result == ERROR_NONE) {
            break;
        }
        LOG_E(TAG, "Action %d failed for %s: %s", static_cast<int>(list.action), device->name, error_to_string(result));
    }
    return result;
}

error_t emit(SystemEventType type, PowerAction action, PowerWakeCause wake_cause = POWER_WAKE_CAUSE_NONE) {
    const PowerEvent event { .action = action, .wake_cause = wake_cause };
    return system_event_emit(type, &event, sizeof(event));
}

/** Drivers that didn't get to prepare must not lose power, so the action isn't performed when an event can't be delivered */
error_t emit_prepare(PowerAction action) {
    const error_t error = emit(KERNEL_EVENT_POWER_PREPARE, action);
    if (error != ERROR_NONE) {
        // Subscribers that poll can have received the event
        emit(KERNEL_EVENT_POWER_RESUMED, action);
    }
    return error;
}

PowerWakeCause get_wake_cause() {
    PowerWakeCause cause = POWER_WAKE_CAUSE_NONE;
    for (auto* device : get_controllers()) {
        if (cause == POWER_WAKE_CAUSE_NONE && device_is_ready(device)) {
            cause = power_controller_get_wake_cause(device);
        }
        device_put(device);
    }
    return cause;
}

error_t perform(PowerAction action, uint32_t wake_after_ms) {
    auto controllers = collect(action, wake_after_ms);
    if (controllers.devices.empty()) {
        return ERROR_NOT_SUPPORTED;
    }

    const error_t prepare_error = emit_prepare(action);
    if (prepare_error != ERROR_NONE) {
        LOG_E(TAG, "Failed to prepare action %d: %s", static_cast<int>(action), error_to_string(prepare_error));
        release_devices(controllers);
        return prepare_error;
    }

    const error_t result = request_with_devices(controllers);
    release_devices(controllers);

    // Drivers that prepared for an action that failed restore their state on this event too
    if (result != ERROR_NONE) {
        emit(KERNEL_EVENT_POWER_RESUMED, action);
    } else if (action == POWER_ACTION_SUSPEND || action == POWER_ACTION_LIGHT_SLEEP) {
        emit(KERNEL_EVENT_POWER_RESUMED, action, get_wake_cause());
    }
    return result;
}

bool is_supported(PowerAction action, uint32_t wake_after_ms) {
    auto controllers = collect(action, wake_after_ms);
    const bool supported = !controllers.devices.empty();
    release_devices(controllers);
    return supported;
}

} // namespace

extern "C" {

bool power_is_supported(PowerAction action) {
    return is_supported(action, 0);
}

bool power_is_supported_with_wake_time(PowerAction action) {
    return is_supported(action, 1);
}

PowerWakeCause power_get_wake_cause(void) {
    return get_wake_cause();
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
