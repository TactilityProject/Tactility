// SPDX-License-Identifier: Apache-2.0

#include <service/manager.h>

#include <tactility/Memory.hpp>
#include <tactility/std/string.hpp>
#include <tactility/std/unordered_map.hpp>
#include <tactility/std/vector.hpp>

#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/delay.h>
#include <tactility/log.h>
#include <tactility/system_event.h>
#include <tactility/time.h>

#include <utility>

#define TAG "service_registration"

// Defined in service_instance.cpp. Internal-only: lets the registry drive state
// transitions without exposing mutation on the public ServiceInstance API.
extern "C" void service_instance_set_state(ServiceInstance* instance, ServiceState state);
extern "C" void service_instance_discard(ServiceInstance* instance);

struct ManifestLedger {
    tt::std::unordered_map<tt::std::string, const ServiceManifest*> manifests;
    Mutex mutex {};

    ManifestLedger() { mutex_construct(&mutex); }
    ~ManifestLedger() { mutex_destruct(&mutex); }
};

struct InstanceEntry {
    /** Tells apart services that used the same id. Can point to unloaded code. */
    const ServiceManifest* manifest;
    /** NULL while its data is created or destroyed */
    ServiceInstance* instance;
    ServiceState state;
};

/**
 * Has an entry for every service that isn't stopped. The task that adds an entry, or changes its state from started to stopping,
 * is the only one that uses the instance to change the service, until that start or stop is finished.
 * When both mutexes are needed, the one of the manifests is locked first.
 */
struct InstanceLedger {
    tt::std::unordered_map<tt::std::string, InstanceEntry> entries;
    Mutex mutex {};

    InstanceLedger() { mutex_construct(&mutex); }
    ~InstanceLedger() { mutex_destruct(&mutex); }
};

static ManifestLedger& get_manifest_ledger() {
    static ManifestLedger* ledger = tt::newObject<ManifestLedger>();
    check(ledger != nullptr);
    return *ledger;
}

static InstanceLedger& get_instance_ledger() {
    static InstanceLedger* ledger = tt::newObject<InstanceLedger>();
    check(ledger != nullptr);
    return *ledger;
}

#define manifest_ledger get_manifest_ledger()
#define instance_ledger get_instance_ledger()

/** Requires the lock of the instances. @return the entry, or the end when the service has none or when another service uses its id */
static auto find_entry(const char* id, const ServiceManifest* manifest) {
    const auto iterator = instance_ledger.entries.find(id);
    return (iterator != instance_ledger.entries.end() && iterator->second.manifest == manifest) ? iterator : instance_ledger.entries.end();
}

/**
 * Changes the entry of a service that the calling task starts or stops.
 * @return false when service_manager_remove_range() removed the service, so its code can be unloaded
 */
static bool set_entry(const char* id, const ServiceManifest* manifest, ServiceInstance* instance, ServiceState state) {
    mutex_lock(&instance_ledger.mutex);
    const auto iterator = find_entry(id, manifest);
    const bool found = iterator != instance_ledger.entries.end();
    if (found) {
        iterator->second.instance = instance;
        iterator->second.state = state;
        if (instance != nullptr) {
            service_instance_set_state(instance, state);
        }
    }
    mutex_unlock(&instance_ledger.mutex);
    return found;
}

static void remove_entry(const char* id, const ServiceManifest* manifest) {
    mutex_lock(&instance_ledger.mutex);
    const auto iterator = find_entry(id, manifest);
    if (iterator != instance_ledger.entries.end()) {
        instance_ledger.entries.erase(iterator);
    }
    mutex_unlock(&instance_ledger.mutex);
}

/** @return false while another task starts or stops the service */
static bool try_discard(const char* id, const ServiceManifest* manifest, bool force) {
    ServiceInstance* instance = nullptr;
    mutex_lock(&instance_ledger.mutex);
    const auto iterator = find_entry(id, manifest);
    if (iterator != instance_ledger.entries.end()) {
        const bool started = iterator->second.state == SERVICE_STATE_STARTED;
        if (!started && !force) {
            mutex_unlock(&instance_ledger.mutex);
            return false;
        }
        // The task that starts or stops the service can still use the instance
        instance = started ? iterator->second.instance : nullptr;
        instance_ledger.entries.erase(iterator);
    }
    mutex_unlock(&instance_ledger.mutex);
    if (instance != nullptr) {
        service_instance_discard(instance);
        tt::deleteObject(instance);
    }
    return true;
}

/** The entry is removed last, so the service can't be started again and its manifest can't be removed before the data is destroyed. */
static void destroy_instance(const char* id, const ServiceManifest* manifest, ServiceInstance* instance) {
    if (!set_entry(id, manifest, nullptr, SERVICE_STATE_STOPPING)) {
        return;
    }
    service_instance_set_state(instance, SERVICE_STATE_STOPPED);
    service_instance_destruct(instance);
    tt::deleteObject(instance);
    remove_entry(id, manifest);
}

extern "C" {

error_t service_manager_add(const ServiceManifest* manifest, bool auto_start) {
    mutex_lock(&manifest_ledger.mutex);
    if (manifest_ledger.manifests.contains(manifest->id)) {
        mutex_unlock(&manifest_ledger.mutex);
        LOG_E(TAG, "Manifest with id '%s' is already registered", manifest->id);
        return ERROR_INVALID_ARGUMENT;
    }
    manifest_ledger.manifests[manifest->id] = manifest;
    mutex_unlock(&manifest_ledger.mutex);

    LOG_I(TAG, "add %s", manifest->id);

    if (auto_start) {
        return service_manager_start(manifest->id);
    }

    return ERROR_NONE;
}

error_t service_manager_remove(const char* id) {
    mutex_lock(&manifest_ledger.mutex);
    mutex_lock(&instance_ledger.mutex);
    const bool stopped = !instance_ledger.entries.contains(id);
    mutex_unlock(&instance_ledger.mutex);
    if (!stopped) {
        mutex_unlock(&manifest_ledger.mutex);
        return ERROR_INVALID_STATE;
    }
    const auto iterator = manifest_ledger.manifests.find(id);
    if (iterator == manifest_ledger.manifests.end()) {
        mutex_unlock(&manifest_ledger.mutex);
        return ERROR_NOT_FOUND;
    }
    manifest_ledger.manifests.erase(iterator);
    mutex_unlock(&manifest_ledger.mutex);

    LOG_I(TAG, "remove %s", id);
    return ERROR_NONE;
}

error_t service_manager_start(const char* id) {
    mutex_lock(&manifest_ledger.mutex);
    const auto manifest_iterator = manifest_ledger.manifests.find(id);
    if (manifest_iterator == manifest_ledger.manifests.end()) {
        mutex_unlock(&manifest_ledger.mutex);
        return ERROR_NOT_FOUND;
    }
    const ServiceManifest* manifest = manifest_iterator->second;
    // The manifest can't be removed while the service has an entry
    mutex_lock(&instance_ledger.mutex);
    const bool added = instance_ledger.entries.try_emplace(id, InstanceEntry { .manifest = manifest, .instance = nullptr, .state = SERVICE_STATE_STARTING }).second;
    mutex_unlock(&instance_ledger.mutex);
    mutex_unlock(&manifest_ledger.mutex);
    if (!added) {
        return ERROR_INVALID_STATE;
    }

    auto* instance = tt::newObject<ServiceInstance>(ServiceInstance { .manifest = nullptr, .data = nullptr, .internal = nullptr });
    if (instance == nullptr) {
        remove_entry(id, manifest);
        return ERROR_OUT_OF_MEMORY;
    }

    error_t error = service_instance_construct(instance, manifest);
    if (error != ERROR_NONE) {
        tt::deleteObject(instance);
        remove_entry(id, manifest);
        return error;
    }

    // Set before on_start() so a service can find itself while starting.
    if (!set_entry(id, manifest, instance, SERVICE_STATE_STARTING)) {
        return ERROR_INVALID_STATE;
    }

    LOG_I(TAG, "start %s", id);
    error = (manifest->on_start != nullptr) ? manifest->on_start(instance, instance->data) : ERROR_NONE;

    if (error == ERROR_NONE) {
        if (!set_entry(id, manifest, instance, SERVICE_STATE_STARTED)) {
            return ERROR_INVALID_STATE;
        }
        ServiceStartedEvent start_event = { .id = id };
        system_event_emit(KERNEL_EVENT_SERVICE_STARTED, &start_event, sizeof(start_event));
        return ERROR_NONE;
    }

    LOG_E(TAG, "Failed to start %s: %s", id, error_to_string(error));
    destroy_instance(id, manifest, instance);
    return ERROR_RESOURCE;
}

error_t service_manager_stop(const char* id) {
    mutex_lock(&instance_ledger.mutex);
    const auto iterator = instance_ledger.entries.find(id);
    if (iterator == instance_ledger.entries.end()) {
        mutex_unlock(&instance_ledger.mutex);
        return ERROR_NOT_FOUND;
    }
    if (iterator->second.state != SERVICE_STATE_STARTED) {
        mutex_unlock(&instance_ledger.mutex);
        return ERROR_INVALID_STATE;
    }
    ServiceInstance* instance = iterator->second.instance;
    const ServiceManifest* manifest = iterator->second.manifest;
    iterator->second.state = SERVICE_STATE_STOPPING;
    service_instance_set_state(instance, SERVICE_STATE_STOPPING);
    mutex_unlock(&instance_ledger.mutex);

    LOG_I(TAG, "stop %s", id);

    if (manifest->on_stop != nullptr) {
        manifest->on_stop(instance, instance->data);
    }

    destroy_instance(id, manifest, instance);

    ServiceStoppedEvent stop_event = { .id = id };
    system_event_emit(KERNEL_EVENT_SERVICE_STOPPED, &stop_event, sizeof(stop_event));

    return ERROR_NONE;
}

ServiceState service_manager_get_state(const char* id) {
    mutex_lock(&instance_ledger.mutex);
    const auto iterator = instance_ledger.entries.find(id);
    const ServiceState state = (iterator != instance_ledger.entries.end()) ? iterator->second.state : SERVICE_STATE_STOPPED;
    mutex_unlock(&instance_ledger.mutex);
    return state;
}

const ServiceManifest* service_manager_find_manifest(const char* id) {
    mutex_lock(&manifest_ledger.mutex);
    const auto iterator = manifest_ledger.manifests.find(id);
    const ServiceManifest* manifest = (iterator != manifest_ledger.manifests.end()) ? iterator->second : nullptr;
    mutex_unlock(&manifest_ledger.mutex);
    return manifest;
}

ServiceInstance* service_manager_find_instance(const char* id) {
    mutex_lock(&instance_ledger.mutex);
    const auto iterator = instance_ledger.entries.find(id);
    auto* instance = (iterator != instance_ledger.entries.end()) ? iterator->second.instance : nullptr;
    mutex_unlock(&instance_ledger.mutex);
    return instance;
}

size_t service_manager_remove_range(const CodeRange* code, uint32_t grace_ms) {
    tt::std::vector<::std::pair<tt::std::string, const ServiceManifest*>> removed;
    mutex_lock(&manifest_ledger.mutex);
    for (auto iterator = manifest_ledger.manifests.begin(); iterator != manifest_ledger.manifests.end();) {
        if (code_range_contains(code, reinterpret_cast<const void*>(iterator->second->create_service))) {
            removed.emplace_back(iterator->first, iterator->second);
            iterator = manifest_ledger.manifests.erase(iterator);
        } else {
            ++iterator;
        }
    }
    mutex_unlock(&manifest_ledger.mutex);

    const TickType_t start = get_ticks();
    for (const auto& [id, manifest] : removed) {
        while (!try_discard(id.c_str(), manifest, get_ticks() - start >= pdMS_TO_TICKS(grace_ms))) {
            delay_millis(1);
        }
        LOG_W(TAG, "Removed %s, as its code is unloaded", id.c_str());
    }
    return removed.size();
}

} // extern "C"
