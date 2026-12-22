// SPDX-License-Identifier: Apache-2.0

#include <cstring>
#include <ranges>
#include <vector>

#include <tactility/driver.h>
#include <tactility/driver_event.h>
#include <tactility/driver_internal.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/time.h>

#define TAG "driver"

constexpr TickType_t SLOW_START_WARNING_TICKS = pdMS_TO_TICKS(100);

struct DriverInternal {
    // Both are guarded by the ledger lock
    int use_count = 0;
    bool destroying = false;
    bool destructing = false;
    const Module* owner = nullptr;
};

struct DriverLedger {
    std::vector<Driver*> drivers;
    uint32_t add_count = 0;
    Mutex mutex {};

    DriverLedger() { mutex_construct(&mutex); }
    ~DriverLedger() { mutex_destruct(&mutex); }

    void lock() { mutex_lock(&mutex); }
    void unlock() { mutex_unlock(&mutex); }
};

static DriverLedger ledger;

static EventChannel event_channel = { .name = "driver", .max_size = sizeof(DriverEventInfo), .internal = nullptr };

extern "C" {

EventChannel* driver_event_channel(void) {
    return &event_channel;
}

error_t driver_construct(Driver* driver) {
    driver->internal = new(std::nothrow) DriverInternal;
    if (driver->internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    return ERROR_NONE;
}

error_t driver_destruct(Driver* driver) {
    auto* internal = driver->internal;

    ledger.lock();
    if (internal->use_count != 0 || internal->destructing) {
        ledger.unlock();
        return ERROR_INVALID_STATE;
    }
    internal->destroying = true;
    internal->destructing = true;
    ledger.unlock();

    // Nullify internal reference before deletion to prevent use-after-free
    driver->internal = nullptr;
    delete internal;

    return ERROR_NONE;
}

error_t driver_begin_destroy(Driver* driver) {
    auto* internal = driver->internal;

    ledger.lock();
    error_t error = ERROR_NONE;
    if (internal->use_count != 0) {
        error = ERROR_RESOURCE_BUSY;
    } else {
        internal->destroying = true;
    }
    ledger.unlock();
    return error;
}

void driver_cancel_destroy(Driver* driver) {
    ledger.lock();
    driver->internal->destroying = false;
    ledger.unlock();
}

error_t driver_add(Driver* driver) {
    LOG_D(TAG, "add %s", driver->name);
    ledger.lock();
    ledger.drivers.push_back(driver);
    ledger.add_count++;
    ledger.unlock();
    const DriverEventInfo info = { .driver = driver, .event = DRIVER_EVENT_ADDED };
    if (event_emit(&event_channel, driver, &info, sizeof(info)) != ERROR_NONE) {
        LOG_E(TAG, "Not all subscribers know that %s was added", driver->name);
    }
    return ERROR_NONE;
}

uint32_t driver_get_add_count(void) {
    ledger.lock();
    const uint32_t count = ledger.add_count;
    ledger.unlock();
    return count;
}

error_t driver_remove(Driver* driver) {
    LOG_D(TAG, "remove %s", driver->name);

    ledger.lock();
    const auto iterator = std::ranges::find(ledger.drivers, driver);
    if (iterator == ledger.drivers.end()) {
        ledger.unlock();
        return ERROR_NOT_FOUND;
    }
    ledger.drivers.erase(iterator);
    ledger.unlock();

    return ERROR_NONE;
}

error_t driver_construct_add(struct Driver* driver) {
    if (driver_construct(driver) != ERROR_NONE) return ERROR_RESOURCE;
    if (driver_add(driver) != ERROR_NONE) return ERROR_RESOURCE;
    return ERROR_NONE;
}

error_t driver_remove_destruct(struct Driver* driver) {
    if (driver_remove(driver) != ERROR_NONE) return ERROR_RESOURCE;
    if (driver_destruct(driver) != ERROR_NONE) return ERROR_RESOURCE;
    return ERROR_NONE;
}

void driver_set_owner(Driver* driver, const Module* owner) {
    driver->internal->owner = owner;
}

bool driver_is_in_use(const Driver* driver) {
    ledger.lock();
    const bool in_use = driver->internal->use_count != 0;
    ledger.unlock();
    return in_use;
}

const Module* driver_get_owner(const Driver* driver) {
    return driver->internal->owner;
}

bool driver_is_compatible(Driver* driver, const char* compatible) {
    if (compatible == nullptr || driver->compatible == nullptr) {
        return false;
    }
    const char** compatible_iterator = driver->compatible;
    while (*compatible_iterator != nullptr) {
        if (strcmp(*compatible_iterator, compatible) == 0) {
            return true;
        }
        compatible_iterator++;
    }
    return false;
}

Driver* driver_find_compatible(const char* compatible) {
    ledger.lock();
    Driver* result = nullptr;
    for (auto* driver : ledger.drivers) {
        if (driver_is_compatible(driver, compatible)) {
            result = driver;
            break;
        }
    }
    ledger.unlock();
    return result;
}

error_t driver_bind(Driver* driver, Device* device) {
    error_t error = ERROR_NONE;

    // Counted before start_device() runs, so a driver can't be destroyed while a device is starting on it
    ledger.lock();
    const bool reserved = !driver->internal->destroying;
    if (reserved) {
        driver->internal->use_count++;
    }
    ledger.unlock();

    if (!reserved || !device_is_added(device)) {
        error = ERROR_INVALID_STATE;
        goto error;
    }

    // Only devices managed by the hotplug poller (devicetree status "okay") are probed
    if (driver->probe != nullptr && (device->flags & DEVICE_FLAG_HOTPLUG) != 0 && driver->probe(device) != ERROR_NONE) {
        error = ERROR_NOT_FOUND;
        goto error;
    }

    if (driver->start_device != nullptr) {
        const TickType_t start_ticks = get_ticks();
        error = driver->start_device(device);
        const TickType_t elapsed_ticks = get_ticks() - start_ticks;
        if (elapsed_ticks > SLOW_START_WARNING_TICKS) {
            LOG_W(TAG, "starting %s with %s took %u ms", device->name, driver->name, static_cast<unsigned>(elapsed_ticks * portTICK_PERIOD_MS));
        }
        if (error != ERROR_NONE) {
            goto error;
        }
    }

    LOG_I(TAG, "bound %s to %s", driver->name, device->name);
    return ERROR_NONE;

error:
    if (reserved) {
        ledger.lock();
        driver->internal->use_count--;
        ledger.unlock();
    }
    return error;
}

error_t driver_unbind(Driver* driver, Device* device) {
    error_t error = ERROR_NONE;
    if (!device_is_added(device)) {
        error = ERROR_INVALID_STATE;
        goto error;
    }

    if (driver->stop_device != nullptr) {
        error = driver->stop_device(device);
        if (error != ERROR_NONE) {
            goto error;
        }
    }

    ledger.lock();
    driver->internal->use_count--;
    ledger.unlock();

    LOG_I(TAG, "unbound %s from %s", driver->name, device->name);

    return ERROR_NONE;

error:
    return error;
}

const struct DeviceType* driver_get_device_type(struct Driver* driver) {
    return driver->device_type;
}

} // extern "C"
