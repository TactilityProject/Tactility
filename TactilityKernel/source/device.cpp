// SPDX-License-Identifier: Apache-2.0

#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/i2s_controller.h>
#include <tactility/drivers/i8080_controller.h>
#include <tactility/drivers/spi_controller.h>
#include <tactility/drivers/uart_controller.h>
#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/device_internal.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/timer.h>
#include <tactility/kernel_worker.h>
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

/**
 * The lifecycle of a device. Changed with `mutex` held, and read without it by the queries.
 * Constructed -> Added (device_add()) -> Starting -> Started (device_start()) -> Stopping -> Added (device_stop())
 * -> Removing -> Constructed (device_remove()). A failed start, stop or removal returns to the state before it.
 */
enum class DeviceState : uint8_t {
    Constructed,
    Added,
    // driver_bind() runs with `mutex` released
    Starting,
    Started,
    // driver_unbind() runs with `mutex` released
    Stopping,
    // device_remove() updates the parent and the ledger and notifies the listeners with `mutex` released
    Removing
};

static bool is_added(DeviceState state) {
    return state != DeviceState::Constructed && state != DeviceState::Removing;
}

static bool is_started(DeviceState state) {
    return state == DeviceState::Started || state == DeviceState::Stopping;
}

struct DeviceInternal {
    /** Address of the API exposed by the device instance. */
    Driver* driver = nullptr;
    /** The driver data for this device (e.g. a mutex) */
    void* driver_data = nullptr;
    // Guards the fields of the device. Never held while driver code or listeners run.
    // Lookups take the ledger lock first and then this mutex (device_get()).
    struct Mutex mutex {};
    // Set while probe() runs, so device_start() and device_stop() wait before they run the driver.
    // The poller doesn't probe a device that is starting or stopping.
    std::atomic<bool> probing { false };
    std::atomic<DeviceState> state { DeviceState::Constructed };
    /** The error of the last start that failed, or ERROR_NONE after a start succeeded */
    std::atomic<error_t> start_error { ERROR_NONE };
    /** Attached child devices */
    std::vector<Device*> children {};
    // device_hotplug_poll_once() state. `round` and `registered` are guarded by the ledger mutex.
    struct {
        uint8_t consecutive = 0; // probe() results differing from `present` so far
        bool present = false;
        uint8_t round = 0; // The last poll round that processed this device
        bool registered = false;
        // The driver reports presence changes with device_hotplug_notify(), so the timer doesn't poll it
        std::atomic<bool> watched { false };
        // A probe was requested with device_hotplug_notify() and hasn't run yet
        std::atomic<bool> notified { false };
        // A device without probe() that failed to start isn't tried again until it is registered again
        std::atomic<bool> start_failed { false };
        // The value of device_start_count when the start was deferred. Tried again once another device started.
        std::atomic<uint32_t> deferred_at { 0 };
    } hotplug;
    // Outstanding device_get() holders. Guarded by `mutex`. Independent of the state -
    // device_get()/device_put() bracket construct/destruct, not start/stop, so a ref can be held
    // across a device_stop(). device_destruct() refuses to run while this is > 0.
    int32_t ref_count = 0;
    // Made by device_create(): the last device_put() after the removal frees it
    bool created = false;
    // Runs when a device from device_create() is freed
    DeviceReleaseFunction release = nullptr;
    void* release_context = nullptr;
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

static EventChannel event_channel = { .name = "device", .max_size = sizeof(DeviceEventInfo), .internal = nullptr };

static void emit_event(Device* device, DeviceEvent event) {
    const DeviceEventInfo info = { .device = device, .event = event };
    if (event_emit(&event_channel, device, &info, sizeof(info)) != ERROR_NONE) {
        LOG_E(TAG, "Not all subscribers got event %d of %s", static_cast<int>(event), device->name);
    }
}

extern "C" {

EventChannel* device_event_channel(void) {
    return &event_channel;
}

#define ledger_lock() mutex_lock(&ledger.mutex)
#define ledger_unlock() mutex_unlock(&ledger.mutex)

#define lock_internal(internal) mutex_lock(&internal->mutex)
#define unlock_internal(internal) mutex_unlock(&internal->mutex)

error_t device_construct(Device* device) {
    device->internal = new(std::nothrow) DeviceInternal;
    if (device->internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    LOG_D(TAG, "construct %s", device->name);
    mutex_construct(&device->internal->mutex);
    return ERROR_NONE;
}

static error_t destruct(Device* device) {
    lock_internal(device->internal);

    auto* internal = device->internal;

    if (internal->ref_count > 0) {
        unlock_internal(device->internal);
        return ERROR_RESOURCE_BUSY;
    }
    if (internal->state != DeviceState::Constructed) {
        unlock_internal(device->internal);
        return ERROR_INVALID_STATE;
    }
    if (!internal->children.empty()) {
        unlock_internal(device->internal);
        return ERROR_INVALID_STATE;
    }
    LOG_D(TAG, "destruct %s", device->name);

    device->internal = nullptr;
    mutex_unlock(&internal->mutex);
    mutex_destruct(&internal->mutex);
    delete internal;

    return ERROR_NONE;
}

error_t device_destruct(Device* device) {
    if (device->internal->created) {
        return ERROR_INVALID_STATE;
    }
    return destruct(device);
}

/** The memory of a device from device_create(): the device, then the configuration and the name */
static size_t get_config_offset() {
    return (sizeof(Device) + alignof(max_align_t) - 1) / alignof(max_align_t) * alignof(max_align_t);
}

error_t device_create(Device* parent, const char* name, const void* config, size_t config_size, Device** out_device) {
    if (parent != nullptr && device_get(parent) != ERROR_NONE) {
        return ERROR_INVALID_STATE;
    }
    const size_t config_offset = get_config_offset();
    const size_t name_offset = config_offset + config_size;
    const MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    auto* memory = static_cast<uint8_t*>(memory_alloc_with_policy(name_offset + strlen(name) + 1, &policy));
    if (memory == nullptr) {
        if (parent != nullptr) device_put(parent);
        return ERROR_OUT_OF_MEMORY;
    }
    if (config_size > 0) {
        memcpy(memory + config_offset, config, config_size);
    }
    strcpy(reinterpret_cast<char*>(memory + name_offset), name);

    auto* device = new (memory) Device {
        .address = 0,
        .name = reinterpret_cast<const char*>(memory + name_offset),
        .config = config_size > 0 ? memory + config_offset : config,
        .parent = parent,
        .flags = DEVICE_FLAG_DYNAMIC,
        .internal = nullptr
    };
    if (device_construct(device) != ERROR_NONE) {
        memory_free(memory);
        if (parent != nullptr) device_put(parent);
        return ERROR_OUT_OF_MEMORY;
    }
    device->internal->created = true;
    device->internal->ref_count = 1;
    *out_device = device;
    return ERROR_NONE;
}

/** Frees a device from device_create() that has no references and was removed */
static void free_created(Device* device) {
    Device* parent = device->parent;
    const DeviceReleaseFunction release = device->internal->release;
    void* release_context = device->internal->release_context;
    const error_t error = destruct(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Can't free %s: %s", device->name, error_to_string(error));
        return;
    }
    if (release != nullptr) {
        release(release_context);
    }
    memory_free(device);
    if (parent != nullptr) {
        device_put(parent);
    }
}

error_t device_stop_remove(Device* device) {
    if (!device_is_added(device)) {
        return ERROR_NONE;
    }
    const error_t error = device_stop(device);
    if (error != ERROR_NONE) {
        return error;
    }
    return device_remove(device);
}

error_t device_destroy(Device* device) {
    const error_t error = device_stop_remove(device);
    if (error != ERROR_NONE) {
        return error;
    }
    device_put(device);
    return ERROR_NONE;
}

/** Add a child to the list of children */
static void device_add_child(Device* device, Device* child) {
    device_lock(device);
    check(is_added(device->internal->state));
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
    const bool invalid = device->internal->state != DeviceState::Constructed;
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

    device->internal->state = DeviceState::Added;
    return ERROR_NONE;
}

error_t device_remove(Device* device) {
    LOG_D(TAG, "remove %s", device->name);
    auto* internal = device->internal;

    // Cleared under the lock that device_start() checks it with, so the device can't be started anymore.
    // The lock is released before taking ledger_lock, as lookups take ledger_lock first.
    lock_internal(internal);
    if (internal->state != DeviceState::Added) {
        unlock_internal(internal);
        return ERROR_INVALID_STATE;
    }
    internal->state = DeviceState::Removing;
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

    emit_event(device, DEVICE_EVENT_REMOVED);

    lock_internal(internal);
    internal->state = DeviceState::Constructed;
    unlock_internal(internal);
    return ERROR_NONE;

failed_ledger_lookup:

    // Re-add to parent
    if (parent != nullptr) {
        device_add_child(parent, device);
    }

    lock_internal(internal);
    internal->state = DeviceState::Added;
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

/** Waits for a probe() that started before the device became Starting or Stopping */
static void wait_for_probe(DeviceInternal* internal) {
    while (internal->probing) {
        delay_millis(1);
    }
}

// Successful starts since boot, so deferred devices are only tried again after another device started
static std::atomic<uint32_t> device_start_count { 0 };

error_t device_start(Device* device) {
    LOG_I(TAG, "start %s", device->name);
    auto* internal = device->internal;
    lock_internal(internal);

    if (!is_added(internal->state) || internal->driver == nullptr) {
        unlock_internal(internal);
        return ERROR_INVALID_STATE;
    }

    // Already started
    if (is_started(internal->state)) {
        unlock_internal(internal);
        return ERROR_NONE;
    }

    // Already starting on another thread
    if (internal->state == DeviceState::Starting) {
        unlock_internal(internal);
        return ERROR_RESOURCE_BUSY;
    }
    internal->state = DeviceState::Starting;
    unlock_internal(internal);

    // Checked after the state is Starting, so device_stop() of the parent either sees this device or is seen here
    if (device->parent != nullptr && !is_owned_by_parent(device, device->parent) && device_is_stopping(device->parent)) {
        lock_internal(internal);
        internal->state = DeviceState::Added;
        unlock_internal(internal);
        return ERROR_RESOURCE_BUSY;
    }

    wait_for_probe(internal);
    // Runs without the mutex, as start_device can add and start child devices
    error_t bind_error = driver_bind(internal->driver, device);

    lock_internal(internal);
    internal->state = (bind_error == ERROR_NONE) ? DeviceState::Started : DeviceState::Added;
    internal->start_error = bind_error;
    if (bind_error == ERROR_NONE) {
        internal->calls.fetch_and(~CALLS_BLOCKED);
    }
    unlock_internal(internal);

    if (bind_error != ERROR_NONE) {
        if (bind_error == ERROR_NOT_FOUND || bind_error == ERROR_PROBE_DEFER) {
            return bind_error;
        }
        return ERROR_RESOURCE;
    }
    device_start_count++;

    emit_event(device, DEVICE_EVENT_STARTED);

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

error_t device_call_begin_wait(Device* device) {
    error_t error = device_call_begin(device);
    // The device stays started until the driver has stopped
    while (error != ERROR_NONE && is_started(device->internal->state)) {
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
        const DeviceState state = child->internal->state;
        const bool running = state == DeviceState::Starting || is_started(state);
        if (running && !is_owned_by_parent(child, device)) {
            return child;
        }
    }
    return nullptr;
}

/** Ends a stop that failed. Another stop can't begin until the subscribers know that the device still runs. */
static void cancel_stop(Device* device) {
    emit_event(device, DEVICE_EVENT_STOP_FAILED);
    lock_internal(device->internal);
    device->internal->state = DeviceState::Started;
    unlock_internal(device->internal);
}

error_t device_stop(Device* device) {
    LOG_I(TAG, "stop %s", device->name);
    auto* internal = device->internal;
    lock_internal(internal);

    if (!is_added(internal->state)) {
        unlock_internal(internal);
        return ERROR_INVALID_STATE;
    }

    if (!is_started(internal->state)) {
        unlock_internal(internal);
        return ERROR_NONE;
    }

    // Already stopping on another thread
    if (internal->state == DeviceState::Stopping) {
        unlock_internal(internal);
        return ERROR_RESOURCE_BUSY;
    }
    internal->state = DeviceState::Stopping;
    unlock_internal(internal);

    emit_event(device, DEVICE_EVENT_STOPPING);

    // Checked after the notification, as subscribers can stop the children that they created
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

    wait_for_probe(internal);
    error_t unbind_error = driver_unbind(internal->driver, device);

    if (unbind_error != ERROR_NONE) {
        internal->calls.fetch_and(~CALLS_BLOCKED);
        cancel_stop(device);
        return ERROR_RESOURCE;
    }

    lock_internal(internal);
    internal->state = DeviceState::Added;
    unlock_internal(internal);

    emit_event(device, DEVICE_EVENT_STOPPED);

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
    Device* child = nullptr;
    error_t error = device_create(parent, name, nullptr, 0, &child);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_driver(child, driver);
    error = device_add(child);
    if (error == ERROR_NONE) {
        error = device_start(child);
    }
    if (error != ERROR_NONE) {
        device_destroy(child);
        return error;
    }
    *out_child = child;
    return ERROR_NONE;
}

error_t device_destroy_child(Device** child) {
    if (*child == nullptr) {
        return ERROR_NONE;
    }
    const error_t error = device_destroy(*child);
    if (error == ERROR_NONE) {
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
    assert(!is_started(device->internal->state));
    Device* previous = device->parent;
    device->parent = parent;
    // A device from device_create() holds a reference to its parent
    if (device->internal->created && parent != previous) {
        if (parent != nullptr) {
            check(device_get(parent) == ERROR_NONE);
        }
        if (previous != nullptr) {
            device_put(previous);
        }
    }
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
    return is_started(device->internal->state);
}

error_t device_get_start_error(const Device* device) {
    return device->internal->start_error;
}

bool device_is_stopping(const Device* device) {
    return device->internal->state == DeviceState::Stopping;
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
    return is_added(device->internal->state);
}

void device_lock(Device* device) {
    mutex_lock(&device->internal->mutex);
}

bool device_try_lock(Device* device, TickType_t timeout) {
    return mutex_try_lock(&device->internal->mutex, timeout);
}

void device_unlock(Device* device) {
    mutex_unlock(&device->internal->mutex);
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

void device_set_release(Device* device, DeviceReleaseFunction release, void* context) {
    check(device->internal->created);
    lock_internal(device->internal);
    device->internal->release = release;
    device->internal->release_context = context;
    unlock_internal(device->internal);
}

void device_put(Device* device) {
    auto* internal = device->internal;
    lock_internal(internal);
    check(internal->ref_count > 0);
    internal->ref_count--;
    const bool release = internal->created && internal->ref_count == 0 && internal->state == DeviceState::Constructed;
    unlock_internal(internal);
    if (release) {
        free_created(device);
    }
}

const DeviceType* device_get_type(Device* device) {
    return device->internal->driver ? device->internal->driver->device_type : NULL;
}

/** Calls on_device for the devices of the snapshot that are still added, then releases their references */
static void visit_snapshot(const std::vector<Device*>& snapshot, void* callback_context, bool(*on_device)(Device* device, void* context)) {
    bool visiting = true;
    for (auto* device : snapshot) {
        if (visiting && device_is_added(device)) {
            visiting = on_device(device, callback_context);
        }
        device_put(device);
    }
}

/** Takes a reference to every device of the ledger, or to those of @a type when @a filter_type is set */
static std::vector<Device*> take_ledger_snapshot(bool filter_type, const DeviceType* type) {
    std::vector<Device*> snapshot;
    ledger_lock();
    snapshot.reserve(ledger.devices.size());
    for (auto* device : ledger.devices) {
        const auto* driver = device->internal->driver;
        const bool matches = !filter_type || (driver != nullptr && driver->device_type == type);
        if (matches && device_get(device) == ERROR_NONE) {
            snapshot.push_back(device);
        }
    }
    ledger_unlock();
    return snapshot;
}

void device_for_each(void* callback_context, bool(*on_device)(Device* device, void* context)) {
    visit_snapshot(take_ledger_snapshot(false, nullptr), callback_context, on_device);
}

void device_for_each_child(Device* device, void* callbackContext, bool(*on_device)(Device* device, void* context)) {
    std::vector<Device*> snapshot;
    device_lock(device);
    snapshot.reserve(device->internal->children.size());
    for (auto* child : device->internal->children) {
        if (device_get(child) == ERROR_NONE) {
            snapshot.push_back(child);
        }
    }
    device_unlock(device);
    visit_snapshot(snapshot, callbackContext, on_device);
}

size_t device_get_child_count(Device* device) {
    return device->internal->children.size();
}

void device_for_each_of_type(const DeviceType* type, void* callbackContext, bool(*on_device)(Device* device, void* context)) {
    visit_snapshot(take_ledger_snapshot(true, type), callbackContext, on_device);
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
        if (driver != nullptr && driver->device_type == type && is_started(device->internal->state)) {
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
        if (driver != nullptr && driver->device_type == type && is_started(device->internal->state)) {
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

// Set while a poll is queued on the kernel worker or runs there, so a slow probe() doesn't make polls pile up
static std::atomic<bool> hotplug_poll_pending { false };

static error_t poll_hotplug_devices(bool include_watched);

static void hotplug_poll_on_worker(void*) {
    poll_hotplug_devices(false);
    hotplug_poll_pending = false;
}

// probe(), start_device and stop_device run on the kernel worker, so a slow driver doesn't delay the other timers
static void hotplug_timer_callback(void*) {
    if (!hotplug_poll_pending.exchange(true) && kernel_worker_queue(hotplug_poll_on_worker, nullptr) != ERROR_NONE) {
        hotplug_poll_pending = false;
    }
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
        hotplug.start_failed = false;
        // The round wraps around, so a device that was never polled could hold any value, including the next
        // round's. One round behind the current one is never mistaken for already processed.
        hotplug.round = static_cast<uint8_t>(hotplug_round - 1);
    } else {
        ledger_unlock();
        return;
    }
    auto* driver = device->internal->driver;
    ledger_unlock();

    // Runs without the ledger lock: never run driver code under a lock
    if (driver == nullptr || driver->probe == nullptr || driver->watch == nullptr || driver->watch(device, true) != ERROR_NONE) {
        return;
    }
    ledger_lock();
    const bool registered = hotplug.registered;
    if (registered) {
        hotplug.watched = true;
    }
    ledger_unlock();
    if (!registered) {
        driver->watch(device, false);
    }
}

void device_hotplug_unregister(Device* device) {
    ledger_lock();
    auto& hotplug = device->internal->hotplug;
    if (!hotplug.registered) {
        ledger_unlock();
        return;
    }
    hotplug.registered = false;
    device->flags &= ~DEVICE_FLAG_HOTPLUG;
    const bool watched = hotplug.watched.exchange(false);
    auto* driver = device->internal->driver;
    ledger_unlock();
    if (watched) {
        driver->watch(device, false);
    }
}

/**
 * Finds the first registered device in the ledger that wasn't processed in @a round yet, and marks it as processed.
 * Devices that are added or removed during a poll can't make it skip or repeat a device.
 * @return the device, pinned with device_get(), or nullptr when every device was processed
 */
static Device* next_hotplug_device(uint8_t round, bool include_watched) {
    ledger_lock();
    for (Device* device : ledger.devices) {
        auto& hotplug = device->internal->hotplug;
        if (!hotplug.registered || hotplug.round == round) {
            continue;
        }
        // A watched device is only polled when a notification wasn't handled yet
        if (!include_watched && hotplug.watched && !hotplug.notified) {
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
 * Starts or stops @a device per its driver's probe(), or starts it when it has no probe.
 * The result of a watched device takes effect without debouncing.
 * @return the error of a device without probe() that failed to start
 */
static error_t poll_hotplug_device(Device* device) {
    auto* internal = device->internal;
    const bool watched = internal->hotplug.watched;
    if (watched) {
        internal->hotplug.notified = false;
    }

    lock_internal(internal);
    auto* driver = internal->driver;
    const DeviceState state = internal->state;
    const bool started = is_started(state);
    // A device that is starting or stopping, or that another task probes, is probed in a later round
    const bool probe = driver != nullptr && driver->probe != nullptr && state != DeviceState::Starting && state != DeviceState::Stopping &&
        !internal->probing;
    if (probe) {
        internal->probing = true;
    }
    unlock_internal(internal);

    if (driver == nullptr) {
        return ERROR_NONE;
    }

    if (driver->probe == nullptr) {
        const uint32_t start_count = device_start_count;
        if (started || internal->hotplug.start_failed ||
            (internal->start_error == ERROR_PROBE_DEFER && internal->hotplug.deferred_at == start_count)) {
            return ERROR_NONE;
        }
        const error_t error = device_start(device);
        if (error == ERROR_PROBE_DEFER) {
            internal->hotplug.deferred_at = start_count;
            LOG_D(TAG, "%s waits for another device", device->name);
        } else if (error != ERROR_NONE && error != ERROR_RESOURCE_BUSY && error != ERROR_INVALID_STATE) {
            // Busy or invalid means another task starts it, or it can't start yet
            internal->hotplug.start_failed = true;
            LOG_E(TAG, "%s failed to start: %s", device->name, error_to_string(error));
        }
        return error;
    }

    if (!probe) {
        // The next poll of the timer probes it
        if (watched) {
            internal->hotplug.notified = true;
        }
        return ERROR_NONE;
    }

    // Runs without the mutex: never run driver code under a lock
    const bool present = driver->probe(device) == ERROR_NONE;
    internal->probing = false;

    lock_internal(internal);
    if (!present && internal->state == DeviceState::Added) {
        // The error of an earlier start doesn't apply to absent hardware
        internal->start_error = ERROR_NOT_FOUND;
    }
    bool act = false;
    if (watched) {
        act = present != internal->hotplug.present;
    } else if (present == internal->hotplug.present) {
        internal->hotplug.consecutive = 0;
    } else if (++internal->hotplug.consecutive >= DEVICE_HOTPLUG_DEBOUNCE_COUNT) {
        // hotplug.present isn't committed yet - only once the action below actually
        // succeeds. Otherwise a failed device_start()/device_stop() would leave it matching
        // the next stable probe(), and the poller would never retry.
        internal->hotplug.consecutive = 0;
        act = true;
    }
    unlock_internal(internal);

    if (act) {
        if ((present ? device_start(device) : device_stop(device)) == ERROR_NONE) {
            lock_internal(internal);
            internal->hotplug.present = present;
            unlock_internal(internal);
        } else if (watched) {
            // Tried again by the next poll of the timer
            internal->hotplug.notified = true;
        }
    }
    return ERROR_NONE;
}

static void notified_on_worker(void* context) {
    auto* device = static_cast<Device*>(context);
    ledger_lock();
    const bool watched = device->internal->hotplug.registered && device->internal->hotplug.watched;
    ledger_unlock();
    if (watched) {
        poll_hotplug_device(device);
    } else {
        device->internal->hotplug.notified = false;
    }
    device_put(device);
}

void device_hotplug_notify(Device* device) {
    auto& hotplug = device->internal->hotplug;
    if (hotplug.notified.exchange(true)) {
        return;
    }
    // When it can't be queued, the next poll of the timer probes it
    if (device_get(device) == ERROR_NONE && kernel_worker_queue(notified_on_worker, device) != ERROR_NONE) {
        device_put(device);
    }
}

error_t device_hotplug_poll_once(void) {
    return poll_hotplug_devices(true);
}

static bool poll_hotplug_round(bool include_watched, error_t* first_start_error);

// Deferred devices are tried again in another round as long as devices start, so a wrong order doesn't delay them
static error_t poll_hotplug_devices(bool include_watched) {
    error_t first_start_error = ERROR_NONE;
    bool deferred;
    uint32_t start_count;
    do {
        start_count = device_start_count;
        deferred = poll_hotplug_round(include_watched, &first_start_error);
    } while (deferred && device_start_count != start_count);
    return first_start_error;
}

/**
 * @param[in,out] first_start_error receives the first error of a start that wasn't deferred, when it has no error yet
 * @return whether the start of a device was deferred
 */
static bool poll_hotplug_round(bool include_watched, error_t* first_start_error) {
    ledger_lock();
    const uint8_t round = ++hotplug_round;
    ledger_unlock();

    // One device at a time, without the ledger lock: starting or stopping a device may add or remove child devices
    bool deferred = false;
    Device* device;
    while ((device = next_hotplug_device(round, include_watched)) != nullptr) {
        const error_t error = poll_hotplug_device(device);
        if (error == ERROR_PROBE_DEFER) {
            deferred = true;
        } else if (error != ERROR_NONE && *first_start_error == ERROR_NONE) {
            *first_start_error = error;
        }
        device_put(device);
    }
    return deferred;
}

void device_hotplug_start_polling(void) {
    if (hotplug_timer != nullptr) {
        return;
    }
    hotplug_timer = timer_alloc(TIMER_TYPE_PERIODIC, pdMS_TO_TICKS(HOTPLUG_FAST_INTERVAL_MS), hotplug_timer_callback, nullptr);
    timer_start(hotplug_timer);
}

} // extern "C"
