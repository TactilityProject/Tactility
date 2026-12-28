// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/usb_host_device.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <atomic>
#include <cstdio>

#define TAG "usb_host_device"

extern "C" Driver usb_host_composite_driver;

namespace {

constexpr size_t INTERFACE_DESCRIPTOR_SIZE = 9;
constexpr size_t ENDPOINT_DESCRIPTOR_SIZE = 7;
constexpr size_t INTERFACE_ASSOCIATION_DESCRIPTOR_SIZE = 8;
constexpr uint16_t MAX_PACKET_SIZE_MASK = 0x07FF;
constexpr uint8_t REQUEST_GET_DESCRIPTOR = 0x06;
constexpr uint16_t LANGUAGE_US_ENGLISH = 0x0409;
constexpr size_t MAX_STRING_DESCRIPTOR_SIZE = 255;
constexpr size_t CHILD_NAME_SIZE = 32;

// region Composite driver state

struct Child {
    Device device {};
    UsbHostInterface function {};
    char name[CHILD_NAME_SIZE] {};
    Child* next = nullptr;
};

struct Composite {
    // Read by usb_host_device_receive() on the task of the transport while children are added
    std::atomic<Child*> children { nullptr };
    // Children that failed to start while a reference to their device was held
    Child* retired = nullptr;
};

// endregion

/** @return the USB device of a USB device or one of its interface devices */
Device* get_usb_device(Device* device) {
    return device_get_type(device) == &USB_HOST_INTERFACE_TYPE ? device_get_parent(device) : device;
}

const UsbHostDeviceConfig* get_config(Device* device) {
    return static_cast<const UsbHostDeviceConfig*>(get_usb_device(device)->config);
}

/** @return the driver with the compatible string, when it is a driver for this type of device */
Driver* find_driver(const char* compatible, const DeviceType* type) {
    Driver* driver = driver_find_compatible(compatible);
    if (driver != nullptr && driver->device_type != type) {
        LOG_W(TAG, "%s has the wrong device type for %s", driver->name, compatible);
        return nullptr;
    }
    return driver;
}

Driver* find_device_driver(const UsbHostDeviceInfo& info) {
    char compatible[16];
    snprintf(compatible, sizeof(compatible), "usb,%04x:%04x", info.vendor_id, info.product_id);
    return find_driver(compatible, &USB_HOST_DEVICE_TYPE);
}

Driver* find_function_driver(const UsbHostInterface& function) {
    char compatible[24];
    snprintf(compatible, sizeof(compatible), "usb,class:%02x.%02x.%02x", function.function_class, function.function_subclass, function.function_protocol);
    if (Driver* driver = find_driver(compatible, &USB_HOST_INTERFACE_TYPE)) {
        return driver;
    }
    snprintf(compatible, sizeof(compatible), "usb,class:%02x.%02x", function.function_class, function.function_subclass);
    if (Driver* driver = find_driver(compatible, &USB_HOST_INTERFACE_TYPE)) {
        return driver;
    }
    snprintf(compatible, sizeof(compatible), "usb,class:%02x", function.function_class);
    return find_driver(compatible, &USB_HOST_INTERFACE_TYPE);
}

error_t add_start(Device* device, Device* parent, Driver* driver) {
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

error_t stop_remove(Device* device) {
    // A device that failed to start is destructed already, unless a reference to it was held
    if (device->internal == nullptr) {
        return ERROR_NONE;
    }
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

void deliver(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    if (!device_is_ready(device)) {
        return;
    }
    const auto* api = static_cast<const UsbHostDriverApi*>(device_get_driver(device)->api);
    if (api != nullptr && api->on_data != nullptr) {
        api->on_data(device, endpoint_address, data, length);
    }
}

// region Composite driver

bool contains_interface(const UsbHostInterface& function, uint8_t interface_number) {
    return interface_number >= function.interface_number && interface_number - function.interface_number < function.interface_count;
}

Child* find_child(const Composite& composite, uint8_t interface_number) {
    for (Child* child = composite.children.load(); child != nullptr; child = child->next) {
        if (contains_interface(child->function, interface_number)) {
            return child;
        }
    }
    return nullptr;
}

/**
 * Adds a child for the function when a driver supports it and no earlier function has its first interface.
 * @return true when the function has a child
 */
bool bind_function(Device* device, Composite& composite, const UsbHostInterface& function) {
    if (Child* child = find_child(composite, function.interface_number)) {
        return child->function.interface_number == function.interface_number && child->function.interface_count == function.interface_count;
    }
    Driver* driver = find_function_driver(function);
    if (driver == nullptr) {
        return false;
    }
    auto* child = tt::newObject<Child>();
    if (child == nullptr) {
        LOG_E(TAG, "Out of memory for interface %u of %s", function.interface_number, device->name);
        return false;
    }
    child->function = function;
    snprintf(child->name, sizeof(child->name), "%s.%u", device->name, function.interface_number);
    child->device.name = child->name;
    child->device.config = &child->function;
    if (add_start(&child->device, device, driver) != ERROR_NONE) {
        if (child->device.internal == nullptr) {
            tt::deleteObject(child);
        } else {
            // A task that got the device while it started still uses it
            child->next = composite.retired;
            composite.retired = child;
        }
        return false;
    }
    child->next = composite.children.load();
    composite.children.store(child);
    return true;
}

/** @return true when a child for a single interface uses an interface of the association */
bool has_interface_child(const Composite& composite, const UsbHostInterface& association) {
    for (Child* child = composite.children.load(); child != nullptr; child = child->next) {
        if (child->function.interface_count == 1 && contains_interface(association, child->function.interface_number)) {
            return true;
        }
    }
    return false;
}

void bind_functions(Device* device, Composite& composite) {
    const UsbHostDeviceConfig* config = get_config(device);
    // The interfaces of an association are one function when a driver supports it, and functions of their own otherwise
    UsbHostInterface association {};
    const uint8_t* descriptor = nullptr;
    while ((descriptor = usb_descriptor_next(config->configuration_descriptor, config->configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION && descriptor[0] >= INTERFACE_ASSOCIATION_DESCRIPTOR_SIZE) {
            const UsbHostInterface function = { descriptor[2], descriptor[3], descriptor[4], descriptor[5], descriptor[6] };
            association = {};
            // The interfaces of an association whose driver failed to start get their own drivers
            if (!has_interface_child(composite, function) && bind_function(device, composite, function)) {
                association = function;
            }
        } else if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE && descriptor[0] >= INTERFACE_DESCRIPTOR_SIZE && descriptor[3] == 0) {
            const UsbHostInterface function = { descriptor[2], 1, descriptor[5], descriptor[6], descriptor[7] };
            if (!contains_interface(association, function.interface_number)) {
                bind_function(device, composite, function);
            }
        }
    }
}

/** @return the number of the interface with the endpoint, or -1 */
int find_interface_of_endpoint(const UsbHostDeviceConfig& config, uint8_t endpoint_address) {
    int interface_number = -1;
    const uint8_t* descriptor = nullptr;
    while ((descriptor = usb_descriptor_next(config.configuration_descriptor, config.configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE && descriptor[0] >= INTERFACE_DESCRIPTOR_SIZE) {
            interface_number = descriptor[2];
        } else if (descriptor[1] == USB_DESCRIPTOR_TYPE_ENDPOINT && descriptor[0] >= ENDPOINT_DESCRIPTOR_SIZE && descriptor[2] == endpoint_address) {
            return interface_number;
        }
    }
    return -1;
}

void composite_receive(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    auto* composite = static_cast<Composite*>(device_get_driver_data(device));
    const int interface_number = find_interface_of_endpoint(*get_config(device), endpoint_address);
    if (interface_number < 0) {
        return;
    }
    if (Child* child = find_child(*composite, static_cast<uint8_t>(interface_number))) {
        deliver(&child->device, endpoint_address, data, length);
    }
}

error_t composite_start(Device* device) {
    auto* composite = tt::newObject<Composite>();
    if (composite == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    device_set_driver_data(device, composite);
    bind_functions(device, *composite);
    return ERROR_NONE;
}

error_t composite_stop(Device* device) {
    auto* composite = static_cast<Composite*>(device_get_driver_data(device));
    // A child stays in the list while a reference to its device remains, so a retry continues with it
    while (Child* child = composite->children.load()) {
        const error_t error = stop_remove(&child->device);
        if (error != ERROR_NONE) {
            return error;
        }
        composite->children.store(child->next);
        tt::deleteObject(child);
    }
    while (Child* child = composite->retired) {
        const error_t error = stop_remove(&child->device);
        if (error != ERROR_NONE) {
            return error;
        }
        composite->retired = child->next;
        tt::deleteObject(child);
    }
    device_set_driver_data(device, nullptr);
    tt::deleteObject(composite);
    return ERROR_NONE;
}

// endregion

/** Appends a code point as UTF-8 when it fits in front of the terminator */
bool append_utf8(char* out, size_t out_size, size_t& position, uint32_t code_point) {
    const size_t size = code_point < 0x80 ? 1 : code_point < 0x800 ? 2 : code_point < 0x10000 ? 3 : 4;
    if (position + size >= out_size) {
        return false;
    }
    if (size == 1) {
        out[position++] = static_cast<char>(code_point);
        return true;
    }
    constexpr uint8_t LEAD[] = { 0, 0, 0xC0, 0xE0, 0xF0 };
    out[position++] = static_cast<char>(LEAD[size] | (code_point >> (6 * (size - 1))));
    for (size_t i = size - 1; i > 0; i--) {
        out[position++] = static_cast<char>(0x80 | ((code_point >> (6 * (i - 1))) & 0x3F));
    }
    return true;
}

} // namespace

extern "C" {

const DeviceType USB_HOST_DEVICE_TYPE {
    .name = "usb_host_device",
};

const DeviceType USB_HOST_INTERFACE_TYPE {
    .name = "usb_host_interface",
};

Driver usb_host_composite_driver = {
    .name = "usb_host_composite",
    .compatible = (const char*[]) { USB_HOST_COMPATIBLE_COMPOSITE, nullptr },
    .start_device = composite_start,
    .stop_device = composite_stop,
    .probe = nullptr,
    .api = nullptr,
    .device_type = &USB_HOST_DEVICE_TYPE,
    .internal = nullptr,
};

// region Descriptors

const uint8_t* usb_descriptor_next(const uint8_t* descriptors, size_t length, const uint8_t* current) {
    const uint8_t* end = descriptors + length;
    const uint8_t* next = current == nullptr ? descriptors : current + current[0];
    const size_t remaining = static_cast<size_t>(end - next);
    if (remaining < 2 || next[0] < 2 || next[0] > remaining) {
        return nullptr;
    }
    return next;
}

// endregion

// region Transport functions

error_t usb_host_device_add_start(Device* device, Device* parent) {
    const auto* config = static_cast<const UsbHostDeviceConfig*>(device->config);
    Driver* driver = find_device_driver(config->info);
    if (driver == nullptr) {
        driver = &usb_host_composite_driver;
    }
    return add_start(device, parent, driver);
}

error_t usb_host_device_stop_remove(Device* device) {
    return stop_remove(device);
}

void usb_host_device_receive(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    if (device_get_driver(device) == &usb_host_composite_driver) {
        composite_receive(device, endpoint_address, data, length);
    } else {
        deliver(device, endpoint_address, data, length);
    }
}

bool usb_host_device_is_interface_bound(Device* device, uint8_t interface_number) {
    if (device_get_driver(device) != &usb_host_composite_driver) {
        return true;
    }
    auto* composite = static_cast<Composite*>(device_get_driver_data(device));
    return find_child(*composite, interface_number) != nullptr;
}

bool usb_host_device_rescan(Device* device) {
    if (device_get_driver(device) != &usb_host_composite_driver) {
        return false;
    }
    if (find_device_driver(get_config(device)->info) != nullptr) {
        return true;
    }
    bind_functions(device, *static_cast<Composite*>(device_get_driver_data(device)));
    return false;
}

// endregion

// region Driver functions

error_t usb_host_get_info(Device* device, UsbHostDeviceInfo* out_info) {
    *out_info = get_config(device)->info;
    return ERROR_NONE;
}

error_t usb_host_get_interface(Device* device, UsbHostInterface* out_interface) {
    if (device_get_type(device) != &USB_HOST_INTERFACE_TYPE) {
        return ERROR_INVALID_ARGUMENT;
    }
    *out_interface = *static_cast<const UsbHostInterface*>(device->config);
    return ERROR_NONE;
}

const uint8_t* usb_host_get_configuration_descriptor(Device* device, size_t* out_length) {
    const auto* config = get_config(device);
    *out_length = config->configuration_descriptor_length;
    return config->configuration_descriptor;
}

error_t usb_host_find_interface(Device* device, uint8_t interface_number, uint8_t alt_setting, UsbInterfaceInfo* out_interface) {
    const auto* config = get_config(device);
    const uint8_t* descriptor = nullptr;
    while ((descriptor = usb_descriptor_next(config->configuration_descriptor, config->configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] != USB_DESCRIPTOR_TYPE_INTERFACE || descriptor[0] < INTERFACE_DESCRIPTOR_SIZE) {
            continue;
        }
        if (descriptor[2] == interface_number && descriptor[3] == alt_setting) {
            *out_interface = {
                .number = descriptor[2],
                .alt_setting = descriptor[3],
                .endpoint_count = descriptor[4],
                .interface_class = descriptor[5],
                .interface_subclass = descriptor[6],
                .interface_protocol = descriptor[7],
                .string_index = descriptor[8],
                .descriptor = descriptor,
            };
            return ERROR_NONE;
        }
    }
    return ERROR_NOT_FOUND;
}

error_t usb_host_find_endpoint(Device* device, const UsbInterfaceInfo* interface_info, UsbTransferType type, bool in, UsbEndpointInfo* out_endpoint) {
    const auto* config = get_config(device);
    const uint8_t* descriptor = interface_info->descriptor;
    while ((descriptor = usb_descriptor_next(config->configuration_descriptor, config->configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE) {
            break;
        }
        if (descriptor[1] != USB_DESCRIPTOR_TYPE_ENDPOINT || descriptor[0] < ENDPOINT_DESCRIPTOR_SIZE) {
            continue;
        }
        const bool is_in = (descriptor[2] & USB_DIRECTION_IN) != 0;
        if ((descriptor[3] & 0x03) == type && is_in == in) {
            *out_endpoint = {
                .address = descriptor[2],
                .type = type,
                .max_packet_size = static_cast<uint16_t>((descriptor[4] | (descriptor[5] << 8)) & MAX_PACKET_SIZE_MASK),
                .interval = descriptor[6],
            };
            return ERROR_NONE;
        }
    }
    return ERROR_NOT_FOUND;
}

error_t usb_host_control_transfer(Device* device, const UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t timeout) {
    const auto* config = get_config(device);
    return config->transport->control_transfer(config->transport_context, setup, data, out_length, timeout);
}

error_t usb_host_get_string(Device* device, uint8_t index, char* out, size_t out_size, TickType_t timeout) {
    out[0] = '\0';
    if (index == 0) {
        return ERROR_NOT_FOUND;
    }
    uint8_t descriptor[MAX_STRING_DESCRIPTOR_SIZE];
    const UsbSetupPacket setup = {
        .request_type = USB_DIRECTION_IN,
        .request = REQUEST_GET_DESCRIPTOR,
        .value = static_cast<uint16_t>((USB_DESCRIPTOR_TYPE_STRING << 8) | index),
        .index = LANGUAGE_US_ENGLISH,
        .length = sizeof(descriptor),
    };
    size_t length = 0;
    const error_t error = usb_host_control_transfer(device, &setup, descriptor, &length, timeout);
    if (error != ERROR_NONE) {
        return error;
    }
    if (length < 2 || descriptor[1] != USB_DESCRIPTOR_TYPE_STRING) {
        return ERROR_RESOURCE;
    }
    if (descriptor[0] < length) {
        length = descriptor[0];
    }

    // UTF-16 little endian after the 2 byte header
    size_t position = 0;
    for (size_t i = 2; i + 1 < length; i += 2) {
        uint32_t code_point = static_cast<uint32_t>(descriptor[i] | (descriptor[i + 1] << 8));
        const bool is_high_surrogate = code_point >= 0xD800 && code_point <= 0xDBFF;
        if (is_high_surrogate && i + 3 < length) {
            const uint32_t low = static_cast<uint32_t>(descriptor[i + 2] | (descriptor[i + 3] << 8));
            if (low >= 0xDC00 && low <= 0xDFFF) {
                code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        if (!append_utf8(out, out_size, position, code_point)) {
            break;
        }
    }
    out[position] = '\0';
    return ERROR_NONE;
}

error_t usb_host_claim_interface(Device* device, uint8_t interface_number, uint8_t alt_setting) {
    const auto* config = get_config(device);
    return config->transport->claim_interface(config->transport_context, interface_number, alt_setting);
}

error_t usb_host_release_interface(Device* device, uint8_t interface_number) {
    const auto* config = get_config(device);
    return config->transport->release_interface(config->transport_context, interface_number);
}

error_t usb_host_transfer(Device* device, uint8_t endpoint_address, uint8_t* data, size_t length, size_t* out_length, TickType_t timeout) {
    const auto* config = get_config(device);
    return config->transport->transfer(config->transport_context, endpoint_address, data, length, out_length, timeout);
}

error_t usb_host_endpoint_listen(Device* device, uint8_t endpoint_address, bool enabled) {
    const auto* config = get_config(device);
    return config->transport->endpoint_listen(config->transport_context, endpoint_address, enabled);
}

error_t usb_host_clear_halt(Device* device, uint8_t endpoint_address) {
    const auto* config = get_config(device);
    return config->transport->clear_halt(config->transport_context, endpoint_address);
}

// endregion

} // extern "C"
