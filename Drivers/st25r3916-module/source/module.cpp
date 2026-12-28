// SPDX-License-Identifier: Apache-2.0
#include <drivers/st25r3916.h>

#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/driver.h>
#include <tactility/drivers/grove.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>
#include <tactility/module.h>

#include <cstdio>

#define TAG "ST25R3916"

/** The chip has no other address */
constexpr int32_t I2C_ADDRESS = 0x50;

extern "C" {

extern Driver st25r3916_driver;
extern Driver st25r3916_i2c_driver;

static Device* find_reader(Device* bus) {
    Device* reader = nullptr;
    device_for_each_child(bus, &reader, [](Device* child, void* context) {
        if (device_get_driver(child) != &st25r3916_i2c_driver) return true;
        *static_cast<Device**>(context) = child;
        return false;
    });
    return reader;
}

/** Adds a device that starts when a reader is connected to the bus */
static void add_reader(Device* bus) {
    char name[32];
    snprintf(name, sizeof(name), "%s_nfc", bus->name);
    constexpr St25r3916I2cConfig config = {.reg = I2C_ADDRESS};
    Device* reader = nullptr;
    error_t error = device_create(bus, name, &config, sizeof(config), &reader);
    if (error == ERROR_NONE) {
        reader->address = I2C_ADDRESS;
        device_set_driver(reader, &st25r3916_i2c_driver);
        error = device_add(reader);
        if (error != ERROR_NONE) device_destroy(reader);
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to add %s: %s", name, error_to_string(error));
        return;
    }
    device_hotplug_register(reader);
}

/** Readers can be connected to the Grove ports that work as an I2C bus */
static void on_device_event(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (device_get_type(device) != &I2C_CONTROLLER_TYPE) return;
    auto* parent = device_get_parent(device);
    if (parent == nullptr || device_get_type(parent) != &GROVE_TYPE) return;

    Device* reader = find_reader(device);
    if (event == DEVICE_EVENT_STARTED && reader == nullptr) {
        add_reader(device);
    } else if (event == DEVICE_EVENT_STOPPING && reader != nullptr) {
        device_hotplug_unregister(reader);
        const error_t error = device_destroy(reader);
        if (error != ERROR_NONE) LOG_W(TAG, "Failed to remove the reader: %s", error_to_string(error));
    } else if (event == DEVICE_EVENT_STOP_FAILED) {
        if (reader != nullptr) {
            device_hotplug_register(reader);
        } else {
            add_reader(device);
        }
    }
}

static EventSubscription* device_subscription = nullptr;

static error_t start() {
    return event_subscribe_callback(device_event_channel(), nullptr, on_device_event, nullptr, &device_subscription);
}

static error_t stop() {
    event_unsubscribe(device_subscription);
    device_subscription = nullptr;
    return ERROR_NONE;
}

static Driver* const st25r3916_drivers[] = {
    &st25r3916_driver,
    &st25r3916_i2c_driver,
    nullptr
};

Module st25r3916_module = {
    .name = "st25r3916",
    .start = start,
    .stop = stop,
    .drivers = st25r3916_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
