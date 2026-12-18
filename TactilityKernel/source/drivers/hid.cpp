// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/hid.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>

#include <cstdio>

#define TAG "hid"

constexpr size_t MAX_CONSUMER_KEY_CALLBACKS = 4;

struct ConsumerKeyCallback {
    HidConsumerKeyCallback callback;
    void* context;
};

struct ConsumerKeyCallbacks {
    // Held while callbacks run, so a removed callback is never called afterwards
    Mutex mutex {};
    ConsumerKeyCallback entries[MAX_CONSUMER_KEY_CALLBACKS] {};
    ConsumerKeyCallbacks() { mutex_construct(&mutex); }
    ~ConsumerKeyCallbacks() { mutex_destruct(&mutex); }
};

static ConsumerKeyCallbacks consumer_key_callbacks;

static const HidDeviceConfig* get_config(Device* device) {
    return static_cast<const HidDeviceConfig*>(device->config);
}

static Driver* find_driver(const HidInfo& info) {
    char compatible[16];
    if (info.vendor_id != 0) {
        snprintf(compatible, sizeof(compatible), "hid,%04x:%04x", info.vendor_id, info.product_id);
        if (Driver* driver = driver_find_compatible(compatible)) {
            return driver;
        }
        snprintf(compatible, sizeof(compatible), "hid,%04x", info.vendor_id);
        if (Driver* driver = driver_find_compatible(compatible)) {
            return driver;
        }
    }
    return driver_find_compatible(HID_COMPATIBLE_GENERIC);
}

extern "C" {

const DeviceType HID_DEVICE_TYPE {
    .name = "hid",
};

error_t hid_device_add_start(Device* device, Device* parent) {
    Driver* driver = find_driver(get_config(device)->info);
    if (driver == nullptr) {
        LOG_E(TAG, "No driver for %s", device->name);
        return ERROR_NOT_FOUND;
    }

    error_t error = device_construct(device);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_parent(device, parent);
    device_set_driver(device, driver);
    error = device_add(device);
    if (error != ERROR_NONE) {
        device_destruct(device);
        return error;
    }
    error = device_start(device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to start %s with %s: %s", device->name, driver->name, error_to_string(error));
        device_remove(device);
        device_destruct(device);
        return error;
    }
    LOG_I(TAG, "%s bound to %s", device->name, driver->name);
    return ERROR_NONE;
}

error_t hid_device_stop_remove(Device* device) {
    // A retry after ERROR_RESOURCE_BUSY finds the device removed already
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

void hid_report_input(Device* device, uint8_t report_id, const uint8_t* data, size_t length) {
    if (!device_is_ready(device)) {
        return;
    }
    const auto* api = static_cast<const HidDriverApi*>(device_get_driver(device)->api);
    if (api != nullptr && api->on_input_report != nullptr) {
        api->on_input_report(device, report_id, data, length);
    }
}

error_t hid_get_info(Device* device, HidInfo* out_info) {
    *out_info = get_config(device)->info;
    return ERROR_NONE;
}

error_t hid_get_report_descriptor(Device* device, const uint8_t** out_descriptor, size_t* out_length) {
    const auto* config = get_config(device);
    if (config->report_descriptor == nullptr || config->report_descriptor_length == 0) {
        return ERROR_NOT_SUPPORTED;
    }
    *out_descriptor = config->report_descriptor;
    *out_length = config->report_descriptor_length;
    return ERROR_NONE;
}

error_t hid_send_report(Device* device, HidReportType type, uint8_t report_id, const uint8_t* data, size_t length) {
    const auto* config = get_config(device);
    if (config->transport == nullptr || config->transport->send_report == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return config->transport->send_report(config->transport_context, type, report_id, data, length);
}

error_t hid_consumer_key_callback_add(HidConsumerKeyCallback callback, void* context) {
    error_t result = ERROR_RESOURCE;
    mutex_lock(&consumer_key_callbacks.mutex);
    for (auto& entry : consumer_key_callbacks.entries) {
        if (entry.callback == nullptr) {
            entry = { callback, context };
            result = ERROR_NONE;
            break;
        }
    }
    mutex_unlock(&consumer_key_callbacks.mutex);
    return result;
}

error_t hid_consumer_key_callback_remove(HidConsumerKeyCallback callback, void* context) {
    error_t result = ERROR_NOT_FOUND;
    mutex_lock(&consumer_key_callbacks.mutex);
    for (auto& entry : consumer_key_callbacks.entries) {
        if (entry.callback == callback && entry.context == context) {
            entry = {};
            result = ERROR_NONE;
        }
    }
    mutex_unlock(&consumer_key_callbacks.mutex);
    return result;
}

void hid_emit_consumer_key(Device* device, uint16_t usage, bool pressed) {
    mutex_lock(&consumer_key_callbacks.mutex);
    for (const auto& entry : consumer_key_callbacks.entries) {
        if (entry.callback != nullptr) {
            entry.callback(device, usage, pressed, entry.context);
        }
    }
    mutex_unlock(&consumer_key_callbacks.mutex);
}

} // extern "C"
