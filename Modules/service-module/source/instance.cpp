// SPDX-License-Identifier: Apache-2.0

#include <service/instance.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>

#include <new>

#define TAG "service_instance"

struct ServiceInstanceInternal {
    Mutex mutex {};
    ServiceState state = SERVICE_STATE_STOPPED;
};

extern "C" {

error_t service_instance_construct(ServiceInstance* instance, const ServiceManifest* manifest) {
    instance->internal = new(std::nothrow) ServiceInstanceInternal;
    if (instance->internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    mutex_construct(&instance->internal->mutex);

    instance->manifest = manifest;
    instance->data = manifest->create_service(manifest);

    LOG_D(TAG, "construct %s", manifest->id);
    return ERROR_NONE;
}

error_t service_instance_destruct(ServiceInstance* instance) {
    auto* internal = instance->internal;

    mutex_lock(&internal->mutex);
    if (internal->state != SERVICE_STATE_STOPPED) {
        mutex_unlock(&internal->mutex);
        return ERROR_INVALID_STATE;
    }
    mutex_unlock(&internal->mutex);

    LOG_D(TAG, "destruct %s", instance->manifest->id);

    instance->manifest->destroy_service(instance->manifest, instance->data);
    instance->data = nullptr;

    instance->internal = nullptr;
    mutex_destruct(&internal->mutex);
    delete internal;

    return ERROR_NONE;
}

/** Internal-only: frees the instance's internals without calling the service. Used by manager.cpp when the code of the service is unloaded. */
void service_instance_discard(ServiceInstance* instance) {
    mutex_destruct(&instance->internal->mutex);
    delete instance->internal;
    instance->internal = nullptr;
}

const ServiceManifest* service_instance_get_manifest(ServiceInstance* instance) {
    return instance->manifest;
}

void* service_instance_get_data(ServiceInstance* instance) {
    return instance->data;
}

ServiceState service_instance_get_state(ServiceInstance* instance) {
    mutex_lock(&instance->internal->mutex);
    ServiceState state = instance->internal->state;
    mutex_unlock(&instance->internal->mutex);
    return state;
}

/** Internal-only: mutate the state of a service instance. Used by service_registration.cpp. */
void service_instance_set_state(ServiceInstance* instance, ServiceState state) {
    mutex_lock(&instance->internal->mutex);
    instance->internal->state = state;
    mutex_unlock(&instance->internal->mutex);
}

} // extern "C"
