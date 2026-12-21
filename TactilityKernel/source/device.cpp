// SPDX-License-Identifier: Apache-2.0

#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/i2s_controller.h>
#include <tactility/drivers/i8080_controller.h>
#include <tactility/drivers/spi_controller.h>
#include <tactility/drivers/uart_controller.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/device_listener_internal.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/check.h>
#include <tactility/Memory.hpp>
#include <tactility/concurrent/recursive_mutex.h>
#include <tactility/concurrent/timer.h>
#include <tactility/delay.h>
#include <tactility/time.h>

#include <atomic>
#include <ranges>
#include <cassert>
#include <cstring>
#include <vector>

#define TAG "device"

/** Set in DeviceInternal::calls while no call into the driver can begin */
constexpr uint32_t CALLS_BLOCKED = 1u << 31;

struct DeviceInternal {
    /** Address of the API exposed by the device instance. */
    Driver* driver = nullptr;
    /** The driver data for this device (e.g. a mutex) */
    void* driver_data = nullptr;
    // The mutex for device operations. Recursive: some drivers (e.g. battery_sense.cpp)
    // legitimately call device_add()/device_start() on a CHILD device from within their own
    // start_device - device_add_child() then locks the PARENT (this same device) again on the
    // same thread. A plain Mutex would deadlock here.
    // NOTE: device_start()/device_stop() do NOT hold this across the driver's
    // start_device/stop_device callback (see state.starting/state.stopping below) - that callback
    // can add/remove child devices, which takes ledger_lock, and lookup helpers
    // (device_get_by_name() etc.) take ledger_lock then this mutex via device_get(). Holding both
    // at once in opposite orders would ABBA-deadlock against those lookups.
    struct RecursiveMutex mutex {};
    // Held across the driver's start_device, stop_device and probe callbacks, so a probe never
    // sees driver data that is being created or torn down. Callbacks may start or stop child
    // devices, which take the child's own callback_mutex.
    struct RecursiveMutex callback_mutex {};
    /** The device state */
    struct {
        int start_result = 0;
        bool started : 1 = false;
        bool added : 1 = false;
        // Set while driver_bind()/driver_unbind() runs, with `mutex` released. Blocks concurrent
        // device_start()/device_stop() calls from racing the same transition; state.stopping is
        // also checked by device_get() so no new ref can be acquired while a stop is in flight.
        bool starting : 1 = false;
        bool stopping : 1 = false;
        // Set while device_remove() updates the parent and the ledger and notifies the listeners, with `mutex` released.
        // Blocks device_destruct() and device_add() until the removal or its rollback finishes.
        bool removing : 1 = false;
    } state;
    /** Attached child devices */
    std::vector<Device*> children {};
    // device_hotplug_poll_once() state. `round` and `registered` are guarded by the ledger mutex.
    struct {
        uint8_t consecutive = 0; // probe() results differing from `present` so far
        bool present = false;
        uint8_t round = 0; // The last poll round that processed this device
        bool registered = false;
    } hotplug;
    // Outstanding device_get() holders. Guarded by `mutex`. Independent of state.started -
    // device_get()/device_put() bracket construct/destruct, not start/stop, so a ref can be held
    // across a device_stop(). device_destruct() refuses to run while this is > 0.
    int32_t ref_count = 0;
    // The number of calls into the driver that are in progress (see device_call_begin()), and CALLS_BLOCKED
    std::atomic<uint32_t> calls { CALLS_BLOCKED };
};

struct DeviceLedger {
    std::vector<Device*> devices;
    Mutex mutex { 0 };

    DeviceLedger() {
        mutex_construct(&mutex);
    }

    ~DeviceLedger() {
        mutex_destruct(&mutex);
    }
};

static DeviceLedger& get_ledger() {
    static DeviceLedger ledger;
    return ledger;
}

#define ledger get_ledger()

extern "C" {

#define ledger_lock() mutex_lock(&ledger.mutex)
#define ledger_unlock() mutex_unlock(&ledger.mutex)

#define lock_internal(internal) recursive_mutex_lock(&internal->mutex)
#define unlock_internal(internal) recursive_mutex_unlock(&internal->mutex)

error_t device_construct(Device* device) {
    device->internal = new(std::nothrow) DeviceInternal;
    if (device->internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    LOG_D(TAG, "construct %s", device->name);
    recursive_mutex_construct(&device->internal->mutex);
    recursive_mutex_construct(&device->internal->callback_mutex);
    return ERROR_NONE;
}

error_t device_destruct(Device* device) {
    lock_internal(device->internal);

    auto* internal = device->internal;

    if (internal->ref_count > 0) {
        unlock_internal(device->internal);
        return ERROR_RESOURCE_BUSY;
    }
    if (internal->state.started || internal->state.added || internal->state.removing) {
        unlock_internal(device->internal);
        return ERROR_INVALID_STATE;
    }
    if (!internal->children.empty()) {
        unlock_internal(device->internal);
        return ERROR_INVALID_STATE;
    }
    LOG_D(TAG, "destruct %s", device->name);

    device->internal = nullptr;
    recursive_mutex_unlock(&internal->mutex);
    recursive_mutex_destruct(&internal->mutex);
    recursive_mutex_destruct(&internal->callback_mutex);
    delete internal;

    return ERROR_NONE;
}

/** Add a child to the list of children */
static void device_add_child(Device* device, Device* child) {
    device_lock(device);
    check(device->internal->state.added);
    device->internal->children.push_back(child);
    device_unlock(device);
}

/** Remove a child from the list of children */
static void device_remove_child(Device* device, Device* child) {
    device_lock(device);
    const auto iterator = std::ranges::find(device->internal->children, child);
    if (iterator != device->internal->children.end()) {
        device->internal->children.erase(iterator);
    }
    device_unlock(device);
}

error_t device_add(Device* device) {
    LOG_D(TAG, "add %s", device->name);

    lock_internal(device->internal);
    const bool invalid = device->internal->state.started || device->internal->state.added || device->internal->state.removing;
    unlock_internal(device->internal);
    if (invalid) {
        return ERROR_INVALID_STATE;
    }

    // Add to ledger
    ledger_lock();
    ledger.devices.push_back(device);
    ledger_unlock();

    // Add self to parent's children list
    auto* parent = device->parent;
    if (parent != nullptr) {
        device_add_child(parent, device);
    }

    device->internal->state.added = true;
    return ERROR_NONE;
}

error_t device_remove(Device* device) {
    LOG_D(TAG, "remove %s", device->name);
    auto* internal = device->internal;

    // Cleared under the lock that device_start() checks it with, so the device can't be started anymore.
    // The lock is released before taking ledger_lock, as lookups take ledger_lock first.
    lock_internal(internal);
    if (internal->state.started || internal->state.starting || !internal->state.added) {
        unlock_internal(internal);
        return ERROR_INVALID_STATE;
    }
    internal->state.added = false;
    internal->state.removing = true;
    unlock_internal(internal);

    // Remove self from parent's children list
    auto* parent = device->parent;
    if (parent != nullptr) {
        device_remove_child(parent, device);
    }

    ledger_lock();
    const auto iterator = std::ranges::find(ledger.devices, device);
    if (iterator == ledger.devices.end()) {
        ledger_unlock();
        goto failed_ledger_lookup;
    }
    ledger.devices.erase(iterator);
    ledger_unlock();

    device_listener_notify(device, DEVICE_EVENT_REMOVED);

    lock_internal(internal);
    internal->state.removing = false;
    unlock_internal(internal);
    return ERROR_NONE;

failed_ledger_lookup:

    // Re-add to parent
    if (parent != nullptr) {
        device_add_child(parent, device);
    }

    lock_internal(internal);
    internal->state.added = true;
    internal->state.removing = false;
    unlock_internal(internal);
    return ERROR_NOT_FOUND;
}

static bool is_bus(Device* device) {
    const auto* type = device_get_type(device);
    return type == &I2C_CONTROLLER_TYPE || type == &I2S_CONTROLLER_TYPE || type == &I8080_CONTROLLER_TYPE ||
        type == &SPI_CONTROLLER_TYPE || type == &UART_CONTROLLER_TYPE;
}

/**
 * Whether the parent's driver created the child, so that driver also stops it in its stop_device callback.
 * Drivers of buses don't create child devices.
 */
static bool is_owned_by_parent(const Device* device, Device* parent) {
    return (device->flags & DEVICE_FLAG_DTS) == 0 && !is_bus(parent);
}

error_t device_start(Device* device) {
    LOG_I(TAG, "start %s", device->name);
    auto* internal = device->internal;
    lock_internal(internal);

    if (!internal->state.added || internal->driver == nullptr) {
        unlock_internal(internal);
        return ERROR_INVALID_STATE;
    }

    // Already started
    if (internal->state.started) {
        unlock_internal(internal);
        return ERROR_NONE;
    }

    // Already starting on another thread
    if (internal->state.starting) {
        unlock_internal(internal);
        return ERROR_RESOURCE_BUSY;
    }
    internal->state.starting = true;
    unlock_internal(internal);

    // Checked after `starting` is set, so device_stop() of the parent either sees this device or is seen here
    if (device->parent != nullptr && !is_owned_by_parent(device, device->parent) && device_is_stopping(device->parent)) {
        lock_internal(internal);
        internal->state.starting = false;
        unlock_internal(internal);
        return ERROR_RESOURCE_BUSY;
    }

    // driver_bind() runs the driver's start_device callback, which may add/start child devices
    // (device_add() takes ledger_lock) - `mutex` must stay released across this call. See the
    // comment on `mutex` above.
    recursive_mutex_lock(&internal->callback_mutex);
    error_t bind_error = driver_bind(internal->driver, device);
    recursive_mutex_unlock(&internal->callback_mutex);

    lock_internal(internal);
    internal->state.starting = false;
    internal->state.started = (bind_error == ERROR_NONE);
    internal->state.start_result = bind_error;
    if (bind_error == ERROR_NONE) {
        internal->calls.fetch_and(~CALLS_BLOCKED);
    }
    unlock_internal(internal);

    if (bind_error != ERROR_NONE) {
        return bind_error == ERROR_NOT_FOUND ? ERROR_NOT_FOUND : ERROR_RESOURCE;
    }

    device_listener_notify(device, DEVICE_EVENT_STARTED);

    return ERROR_NONE;
}

error_t device_call_begin(Device* device) {
    auto& calls = device->internal->calls;
    // Counted before the check, so device_stop() either sees this call or blocks it
    if ((calls.fetch_add(1) & CALLS_BLOCKED) != 0) {
        calls.fetch_sub(1);
        return ERROR_INVALID_STATE;
    }
    return ERROR_NONE;
}

static bool is_started(DeviceInternal* internal) {
    lock_internal(internal);
    const bool started = internal->state.started;
    unlock_internal(internal);
    return started;
}

error_t device_call_begin_wait(Device* device) {
    error_t error = device_call_begin(device);
    // The device stays started until the driver has stopped
    while (error != ERROR_NONE && is_started(device->internal)) {
        delay_millis(1);
        error = device_call_begin(device);
    }
    return error;
}

void device_call_end(Device* device) {
    device->internal->calls.fetch_sub(1);
}

/** Blocks new calls into the driver and waits for the ones in progress. Calls are allowed again when it fails. */
static bool block_calls(DeviceInternal* internal) {
    internal->calls.fetch_or(CALLS_BLOCKED);
    const TickType_t start = get_ticks();
    while (internal->calls.load() != CALLS_BLOCKED) {
        if (get_ticks() - start >= pdMS_TO_TICKS(DEVICE_STOP_TIMEOUT_MS)) {
            internal->calls.fetch_and(~CALLS_BLOCKED);
            return false;
        }
        delay_millis(1);
    }
    return true;
}

/** Requires the lock of the device */
static Device* find_running_child(Device* device) {
    for (auto* child : device->internal->children) {
        lock_internal(child->internal);
        const bool running = child->internal->state.started || child->internal->state.starting;
        unlock_internal(child->internal);
        if (running && !is_owned_by_parent(child, device)) {
            return child;
        }
    }
    return nullptr;
}

/** Ends a stop that failed. Another stop can't begin until the listeners know that the device still runs. */
static void cancel_stop(Device* device) {
    device_listener_notify(device, DEVICE_EVENT_STOP_FAILED);
    lock_internal(device->internal);
    device->internal->state.stopping = false;
    unlock_internal(device->internal);
}

error_t device_stop(Device* device) {
    LOG_I(TAG, "stop %s", device->name);
    auto* internal = device->internal;
    lock_internal(internal);

    if (!internal->state.added) {
        unlock_internal(internal);
        return ERROR_INVALID_STATE;
    }

    if (!internal->state.started) {
        unlock_internal(internal);
        return ERROR_NONE;
    }

    // Already stopping on another thread
    if (internal->state.stopping) {
        unlock_internal(internal);
        return ERROR_RESOURCE_BUSY;
    }
    internal->state.stopping = true;
    unlock_internal(internal);

    device_listener_notify(device, DEVICE_EVENT_STOPPING);

    // Checked after the notification, as listeners can stop the children that they created
    lock_internal(internal);
    const auto* child = find_running_child(device);
    if (child != nullptr) {
        LOG_W(TAG, "%s can't stop: %s is still running", device->name, child->name);
    }
    unlock_internal(internal);
    if (child != nullptr) {
        cancel_stop(device);
        return ERROR_RESOURCE_BUSY;
    }

    if (!block_calls(internal)) {
        LOG_E(TAG, "%s can't stop: a call into its driver didn't return", device->name);
        cancel_stop(device);
        return ERROR_RESOURCE_BUSY;
    }

    recursive_mutex_lock(&internal->callback_mutex);
    error_t unbind_error = driver_unbind(internal->driver, device);
    recursive_mutex_unlock(&internal->callback_mutex);

    if (unbind_error != ERROR_NONE) {
        internal->calls.fetch_and(~CALLS_BLOCKED);
        cancel_stop(device);
        return ERROR_RESOURCE;
    }

    lock_internal(internal);
    internal->state.stopping = false;
    internal->state.started = false;
    internal->state.start_result = 0;
    unlock_internal(internal);

    device_listener_notify(device, DEVICE_EVENT_STOPPED);

    return ERROR_NONE;
}

error_t device_stop_remove_destruct(Device* device) {
    if (device_is_added(device)) {
        error_t error = device_stop(device);
        if (error == ERROR_NONE) {
            error = device_remove(device);
        }
        if (error != ERROR_NONE) {
            return error;
        }
    }
    return device_destruct(device);
}

error_t device_construct_add_start_child(Device* device, Device* parent, Driver* driver, void* driver_data) {
    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_driver_data(device, driver_data);
    device_set_parent(device, parent);
    device_set_driver(device, driver);
    error = device_add(device);
    if (error == ERROR_NONE) {
        error = device_start(device);
        if (error != ERROR_NONE) {
            device_remove(device);
        }
    }
    if (error != ERROR_NONE) {
        device_destruct(device);
    }
    return error;
}

error_t device_create_child(Device* parent, const char* name, Driver* driver, Device** out_child) {
    auto* child = tt::newObject<Device>();
    if (child == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    child->name = name;
    const error_t error = device_construct_add_start_child(child, parent, driver, nullptr);
    if (error == ERROR_NONE) {
        *out_child = child;
    } else if (device_is_constructed(child)) {
        LOG_E(TAG, "%s is still referenced, so its memory isn't freed", name);
    } else {
        tt::deleteObject(child);
    }
    return error;
}

error_t device_destroy_child(Device** child) {
    if (*child == nullptr) {
        return ERROR_NONE;
    }
    const error_t error = device_stop_remove_destruct(*child);
    if (error == ERROR_NONE) {
        tt::deleteObject(*child);
        *child = nullptr;
    }
    return error;
}

error_t device_construct_add(Device* device, const char* compatible) {
    Driver* driver = driver_find_compatible(compatible);
    if (driver == nullptr) {
        LOG_E(TAG, "Can't find driver '%s' for device '%s'", compatible, device->name);
        return ERROR_RESOURCE;
    }

    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to construct device %s: %s", device->name, error_to_string(error));
        goto on_construct_error;
    }

    device_set_driver(device, driver);

    error = device_add(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to add device %s: %s", device->name, error_to_string(error));
        goto on_add_error;
    }

    return ERROR_NONE;

    on_add_error:
    device_destruct(device);
    on_construct_error:
    return error;
}

error_t device_construct_add_start(Device* device, const char* compatible) {
    error_t error = device_construct_add(device, compatible);
    if (error != ERROR_NONE) {
        goto on_construct_add_error;
    }

    error = device_start(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to start device %s: %s", device->name, error_to_string(error));
        goto on_start_error;
    }

    return ERROR_NONE;

on_start_error:
    device_remove(device);
    device_destruct(device);
on_construct_add_error:
    return error;
}

void device_set_parent(Device* device, Device* parent) {
    assert(!device->internal->state.started);
    device->parent = parent;
}

Device* device_get_parent(Device* device) {
    return device->parent;
}

void device_set_driver(Device* device, Driver* driver) {
    device->internal->driver = driver;
}

Driver* device_get_driver(Device* device) {
    return device->internal->driver;
}

bool device_is_ready(const Device* device) {
    return device->internal->state.started;
}

bool device_is_stopping(const Device* device) {
    lock_internal(device->internal);
    const bool stopping = device->internal->state.stopping;
    unlock_internal(device->internal);
    return stopping;
}

bool device_is_compatible(const Device* device, const char* compatible) {
    if (device->internal->driver == nullptr) return false;
    return driver_is_compatible(device->internal->driver, compatible);
}

void device_set_driver_data(Device* device, void* driver_data) {
    device->internal->driver_data = driver_data;
}

void* device_get_driver_data(Device* device) {
    return device->internal->driver_data;
}

bool device_is_added(const Device* device) {
    return device->internal->state.added;
}

void device_lock(Device* device) {
    recursive_mutex_lock(&device->internal->mutex);
}

bool device_try_lock(Device* device, TickType_t timeout) {
    return recursive_mutex_try_lock(&device->internal->mutex, timeout);
}

void device_unlock(Device* device) {
    recursive_mutex_unlock(&device->internal->mutex);
}

bool device_is_constructed(const Device* device) {
    return device->internal != nullptr;
}

error_t device_get(Device* device) {
    auto* internal = device->internal;
    if (!internal) {
        return ERROR_INVALID_STATE;
    }
    lock_internal(internal);
    internal->ref_count++;
    unlock_internal(internal);
    return ERROR_NONE;
}

void device_put(Device* device) {
    auto* internal = device->internal;
    lock_internal(internal);
    check(internal->ref_count > 0);
    internal->ref_count--;
    unlock_internal(internal);
}

const DeviceType* device_get_type(Device* device) {
    return device->internal->driver ? device->internal->driver->device_type : NULL;
}

void device_for_each(void* callback_context, bool(*on_device)(Device* device, void* context)) {
    ledger_lock();
    for (auto* device : ledger.devices) {
        if (!on_device(device, callback_context)) {
            break;
        }
    }
    ledger_unlock();
}

void device_for_each_child(Device* device, void* callbackContext, bool(*on_device)(Device* device, void* context)) {
    for (auto* child_device : device->internal->children) {
        if (!on_device(child_device, callbackContext)) {
            break;
        }
    }
}

size_t device_get_child_count(Device* device) {
    return device->internal->children.size();
}

void device_for_each_of_type(const DeviceType* type, void* callbackContext, bool(*on_device)(Device* device, void* context)) {
    ledger_lock();
    for (auto* device : ledger.devices) {
        auto* driver = device->internal->driver;
        if (driver != nullptr) {
            if (driver->device_type == type) {
                if (!on_device(device, callbackContext)) {
                    break;
                }
            }
        }
    }
    ledger_unlock();
}

bool device_exists_of_type(const DeviceType* type) {
    bool found = false;
    ledger_lock();
    for (auto* device : ledger.devices) {
        auto* driver = device->internal->driver;
        if (driver != nullptr && driver->device_type == type) {
            found = true;
            break;
        }
    }
    ledger_unlock();
    return found;
}

error_t device_get_by_name(const char* name, Device** out_device) {
    ledger_lock();
    Device* found = nullptr;
    for (auto* device : ledger.devices) {
        if (device->name != nullptr && std::strcmp(device->name, name) == 0) {
            found = device;
            break;
        }
    }
    if (found == nullptr) {
        ledger_unlock();
        return ERROR_NOT_FOUND;
    }
    // device_get() takes internal->mutex while still holding ledger_lock here on purpose: it
    // blocks device_remove() (which needs ledger_lock to erase `found`) for the span between
    // finding the device and taking a ref on it, so `found` can't be torn down and freed out from
    // under us in that window. This is the reverse lock order from device_start()/device_stop(),
    // which release internal->mutex before touching ledger_lock - see the comment on
    // DeviceInternal::mutex for why that asymmetry is deadlock-free.
    error_t error = device_get(found);
    ledger_unlock();
    if (error == ERROR_NONE) {
        *out_device = found;
    }
    return error;
}

error_t device_get_first_by_type(const DeviceType* type, Device** out_device) {
    ledger_lock();
    Device* found = nullptr;
    for (auto* device : ledger.devices) {
        auto* driver = device->internal->driver;
        if (driver != nullptr && driver->device_type == type) {
            found = device;
            break;
        }
    }
    if (found == nullptr) {
        ledger_unlock();
        return ERROR_NOT_FOUND;
    }
    error_t error = device_get(found);
    ledger_unlock();
    if (error == ERROR_NONE) {
        *out_device = found;
    }
    return error;
}

error_t device_get_first_active_by_type(const DeviceType* type, Device** out_device) {
    ledger_lock();
    Device* found = nullptr;
    for (auto* device : ledger.devices) {
        auto* driver = device->internal->driver;
        if (driver != nullptr && driver->device_type == type && device->internal->state.started) {
            found = device;
            break;
        }
    }
    if (found == nullptr) {
        ledger_unlock();
        return ERROR_NOT_FOUND;
    }
    error_t error = device_get(found);
    ledger_unlock();
    if (error == ERROR_NONE) {
        *out_device = found;
    }
    return error;
}

bool device_has_active_by_type(const struct DeviceType* type) {
    ledger_lock();
    bool found = false;
    for (auto* device : ledger.devices) {
        auto* driver = device->internal->driver;
        if (driver != nullptr && driver->device_type == type && device->internal->state.started) {
            found = true;
            break;
        }
    }
    ledger_unlock();
    return found;
}

error_t device_get_first_by_compatible(const char* compatible, Device** out_device) {
    ledger_lock();
    Device* found = nullptr;
    for (auto* device : ledger.devices) {
        if (device_is_compatible(device, compatible)) {
            found = device;
            break;
        }
    }
    if (found == nullptr) {
        ledger_unlock();
        return ERROR_NOT_FOUND;
    }
    error_t error = device_get(found);
    ledger_unlock();
    if (error == ERROR_NONE) {
        *out_device = found;
    }
    return error;
}

// The current poll round. Guarded by the ledger mutex.
static uint8_t hotplug_round = 0;

static Timer* hotplug_timer = nullptr;

/** Devices that come up during the boot (e.g. after their power is switched on) start sooner with a short interval at first */
constexpr uint32_t HOTPLUG_FAST_INTERVAL_MS = 100;
constexpr uint32_t HOTPLUG_FAST_POLL_COUNT = 20;
constexpr uint32_t HOTPLUG_INTERVAL_MS = 1000;

/** Only the timer task touches it */
static uint32_t hotplug_fast_polls_left = HOTPLUG_FAST_POLL_COUNT;

static void hotplug_timer_callback(void*) {
    device_hotplug_poll_once();
    if (hotplug_fast_polls_left > 0 && --hotplug_fast_polls_left == 0 &&
        timer_set_interval_from_callback(hotplug_timer, pdMS_TO_TICKS(HOTPLUG_INTERVAL_MS)) != ERROR_NONE) {
        // The command queue was full, so it's tried again on the next poll
        hotplug_fast_polls_left = 1;
    }
}

void device_hotplug_register(Device* device) {
    ledger_lock();
    auto& hotplug = device->internal->hotplug;
    if (!hotplug.registered) {
        if (device->internal->driver != nullptr && device->internal->driver->probe != nullptr) {
            device->flags |= DEVICE_FLAG_HOTPLUG;
        }
        hotplug.registered = true;
        // The round wraps around, so a device that was never polled could hold any value, including the next
        // round's. One round behind the current one is never mistaken for already processed.
        hotplug.round = static_cast<uint8_t>(hotplug_round - 1);
    }
    ledger_unlock();
}

void device_hotplug_unregister(Device* device) {
    ledger_lock();
    auto& hotplug = device->internal->hotplug;
    if (hotplug.registered) {
        hotplug.registered = false;
        device->flags &= ~DEVICE_FLAG_HOTPLUG;
    }
    ledger_unlock();
}

/**
 * Finds the first registered device in the ledger that wasn't processed in @a round yet, and marks it as processed.
 * Devices that are added or removed during a poll can't make it skip or repeat a device.
 * @return the device, pinned with device_get(), or nullptr when every device was processed
 */
static Device* next_hotplug_device(uint8_t round) {
    ledger_lock();
    for (Device* device : ledger.devices) {
        auto& hotplug = device->internal->hotplug;
        if (!hotplug.registered || hotplug.round == round) {
            continue;
        }
        hotplug.round = round;
        // A device that is being stopped can't be pinned, it is polled again in the next round
        if (device_get(device) == ERROR_NONE) {
            ledger_unlock();
            return device;
        }
    }
    ledger_unlock();
    return nullptr;
}

/**
 * Starts or stops @a device per its driver's probe(), or starts it when it has no probe
 * @return the error of a device without probe() that failed to start
 */
static error_t poll_hotplug_device(Device* device) {
    auto* internal = device->internal;

    lock_internal(internal);
    auto* driver = internal->driver;
    const bool started = internal->state.started;
    unlock_internal(internal);

    if (driver == nullptr) {
        return ERROR_NONE;
    }

    if (driver->probe == nullptr) {
        return started ? ERROR_NONE : device_start(device);
    }

    // Device state is read and written under its own mutex, released before calling probe(): never run caller code under a lock
    recursive_mutex_lock(&internal->callback_mutex);
    const bool present = driver->probe(device) == ERROR_NONE;
    recursive_mutex_unlock(&internal->callback_mutex);

    lock_internal(internal);
    bool act = false;
    if (present == internal->hotplug.present) {
        internal->hotplug.consecutive = 0;
    } else if (++internal->hotplug.consecutive >= DEVICE_HOTPLUG_DEBOUNCE_COUNT) {
        // hotplug.present isn't committed yet - only once the action below actually
        // succeeds. Otherwise a failed device_start()/device_stop() would leave it matching
        // the next stable probe(), and the poller would never retry.
        internal->hotplug.consecutive = 0;
        act = true;
    }
    unlock_internal(internal);

    if (act && (present ? device_start(device) : device_stop(device)) == ERROR_NONE) {
        lock_internal(internal);
        internal->hotplug.present = present;
        unlock_internal(internal);
    }
    return ERROR_NONE;
}

error_t device_hotplug_poll_once(void) {
    ledger_lock();
    const uint8_t round = ++hotplug_round;
    ledger_unlock();

    // One device at a time, without the ledger lock: starting or stopping a device may add or remove child devices
    error_t first_mandatory_error = ERROR_NONE;
    Device* device;
    while ((device = next_hotplug_device(round)) != nullptr) {
        const error_t error = poll_hotplug_device(device);
        if (error != ERROR_NONE && first_mandatory_error == ERROR_NONE) {
            first_mandatory_error = error;
        }
        device_put(device);
    }
    return first_mandatory_error;
}

void device_hotplug_start_polling(void) {
    if (hotplug_timer != nullptr) {
        return;
    }
    hotplug_timer = timer_alloc(TIMER_TYPE_PERIODIC, pdMS_TO_TICKS(HOTPLUG_FAST_INTERVAL_MS), hotplug_timer_callback, nullptr);
    timer_start(hotplug_timer);
}

} // extern "C"
