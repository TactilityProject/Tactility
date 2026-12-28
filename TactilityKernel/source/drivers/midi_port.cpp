// SPDX-License-Identifier: Apache-2.0
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/drivers/midi_port.h>
#include <tactility/kernel_worker.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <atomic>
#include <cstdio>

#define TAG "midi_port"

struct MidiPort {
    Device* parent = nullptr;
    Driver* driver = nullptr;
    char name[40] {};
    /** Held while the device is created or destroyed */
    Mutex transition_mutex {};
    /** Guards the device pointer */
    Mutex device_mutex {};
    Device* device = nullptr;
    /** Guarded by transition_mutex */
    bool closed = false;
    std::atomic<bool> connected { false };
    std::atomic<bool> queued { false };
    /** The owner and the queued work each hold one */
    std::atomic<int> references { 1 };

    MidiPort() {
        mutex_construct(&transition_mutex);
        mutex_construct(&device_mutex);
    }
    ~MidiPort() {
        mutex_destruct(&transition_mutex);
        mutex_destruct(&device_mutex);
    }
};

static void release(MidiPort* port) {
    if (port->references.fetch_sub(1) == 1) {
        tt::deleteObject(port);
    }
}

static void set_device(MidiPort* port, Device* device) {
    mutex_lock(&port->device_mutex);
    port->device = device;
    mutex_unlock(&port->device_mutex);
}

/** Requires transition_mutex */
static error_t destroy_device(MidiPort* port) {
    Device* device = port->device;
    if (device == nullptr) {
        return ERROR_NONE;
    }
    const error_t error = device_stop_remove(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to stop %s: %s", port->name, error_to_string(error));
        return error;
    }
    // The pointer is cleared before the reference that keeps the device allocated is released
    set_device(port, nullptr);
    device_put(device);
    return ERROR_NONE;
}

static void update_device(void* context) {
    auto* port = static_cast<MidiPort*>(context);
    // Cleared before the state is read, so a later change queues this again
    port->queued = false;
    mutex_lock(&port->transition_mutex);
    if (!port->closed) {
        if (!port->connected) {
            destroy_device(port);
        } else if (port->device == nullptr) {
            Device* device = nullptr;
            const error_t error = device_create_child(port->parent, port->name, port->driver, &device);
            if (error == ERROR_NONE) {
                set_device(port, device);
            } else {
                LOG_E(TAG, "Failed to create %s: %s", port->name, error_to_string(error));
            }
        }
    }
    mutex_unlock(&port->transition_mutex);
    release(port);
}

static error_t disconnect(MidiPort* port, bool close) {
    port->connected = false;
    mutex_lock(&port->transition_mutex);
    const error_t error = destroy_device(port);
    port->closed = close && error == ERROR_NONE;
    mutex_unlock(&port->transition_mutex);
    return error;
}

extern "C" {

error_t midi_port_create(Device* parent, const char* name, Driver* driver, MidiPort** out_port) {
    auto* port = tt::newObject<MidiPort>();
    if (port == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    port->parent = parent;
    port->driver = driver;
    snprintf(port->name, sizeof(port->name), "%s", name);
    *out_port = port;
    return ERROR_NONE;
}

void midi_port_set_connected(MidiPort* port, bool connected) {
    port->connected = connected;
    if (port->queued.exchange(true)) {
        return;
    }
    port->references.fetch_add(1);
    const error_t error = kernel_worker_queue(update_device, port);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to update %s: %s", port->name, error_to_string(error));
        port->queued = false;
        release(port);
    }
}

error_t midi_port_disconnect(MidiPort* port) {
    return disconnect(port, false);
}

error_t midi_port_free(MidiPort* port) {
    const error_t error = disconnect(port, true);
    if (error == ERROR_NONE) {
        release(port);
    }
    return error;
}

Device* midi_port_get_device(MidiPort* port) {
    mutex_lock(&port->device_mutex);
    Device* device = port->device;
    if (device != nullptr && device_get(device) != ERROR_NONE) {
        device = nullptr;
    }
    mutex_unlock(&port->device_mutex);
    return device;
}

}
