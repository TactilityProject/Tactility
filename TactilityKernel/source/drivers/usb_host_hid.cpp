// SPDX-License-Identifier: Apache-2.0

// USB HID: an interface of the HID class becomes a device on the HID bus

#include <tactility/drivers/hid.h>
#include <tactility/drivers/usb_host_device.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

#define TAG "usb_host_hid"

namespace {

constexpr uint8_t DESCRIPTOR_TYPE_HID = 0x21;
constexpr uint8_t DESCRIPTOR_TYPE_REPORT = 0x22;
// The HID descriptor up to its first class descriptor
constexpr size_t HID_DESCRIPTOR_HEADER_SIZE = 6;
constexpr size_t HID_DESCRIPTOR_ENTRY_SIZE = 3;

constexpr uint8_t SUBCLASS_BOOT = 0x01;
constexpr uint8_t PROTOCOL_MOUSE = 0x02;

constexpr uint8_t REQUEST_TYPE_GET_INTERFACE_DESCRIPTOR = 0x81;
constexpr uint8_t REQUEST_TYPE_CLASS_INTERFACE_OUT = 0x21;
constexpr uint8_t REQUEST_GET_DESCRIPTOR = 0x06;
constexpr uint8_t REQUEST_SET_REPORT = 0x09;
constexpr uint8_t REQUEST_SET_IDLE = 0x0A;
constexpr uint8_t REQUEST_SET_PROTOCOL = 0x0B;
constexpr uint16_t PROTOCOL_BOOT = 0;
constexpr uint16_t PROTOCOL_REPORT = 1;

constexpr size_t MAX_REPORT_DESCRIPTOR_SIZE = 2048;
constexpr size_t MAX_REPORT_SIZE = 64;
// Longer input reports are passed on per packet
constexpr size_t MAX_INPUT_REPORT_SIZE = 1024;
constexpr size_t NAME_SIZE = 40;
constexpr TickType_t REQUEST_TIMEOUT = pdMS_TO_TICKS(1000);

// The boot protocol report of a mouse: 3 buttons, X and Y
constexpr uint8_t BOOT_MOUSE_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
    0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0xC0,
};

struct UsbHostHid {
    // Guards interface, which is nullptr when the interface device is gone
    Mutex mutex {};
    Device* interface = nullptr;
    // Created by this driver, which holds a reference until it stops. Its release frees the context.
    Device* hid = nullptr;
    HidDeviceConfig config {};
    char name[NAME_SIZE] {};
    uint8_t interface_number = 0;
    uint8_t endpoint = 0;
    bool uses_report_ids = false;
    uint8_t report_descriptor[MAX_REPORT_DESCRIPTOR_SIZE] {};
    size_t report_descriptor_length = 0;
    uint16_t max_packet_size = 0;
    // The length of the input report with the id of the last report that filled a packet, including the id
    uint8_t known_report_id = 0;
    size_t known_report_length = 0;
    // The packets of an input report that isn't complete
    uint8_t input_report[MAX_INPUT_REPORT_SIZE] {};
    size_t input_report_length = 0;
    size_t input_report_expected = 0;

    UsbHostHid() { mutex_construct(&mutex); }
    ~UsbHostHid() { mutex_destruct(&mutex); }
};

UsbHostHid* get_context(Device* device) {
    return static_cast<UsbHostHid*>(device_get_driver_data(device));
}

/** @return the length of the report descriptor from the HID descriptor of the interface, 0 when it has none */
size_t find_report_descriptor_length(Device* device, const UsbInterfaceInfo& interface) {
    size_t length = 0;
    const uint8_t* descriptors = usb_host_get_configuration_descriptor(device, &length);
    const uint8_t* descriptor = interface.descriptor;
    while ((descriptor = usb_descriptor_next(descriptors, length, descriptor)) != nullptr && descriptor[1] != USB_DESCRIPTOR_TYPE_INTERFACE) {
        if (descriptor[1] != DESCRIPTOR_TYPE_HID || descriptor[0] < HID_DESCRIPTOR_HEADER_SIZE) {
            continue;
        }
        const size_t count = std::min<size_t>(descriptor[5], (descriptor[0] - HID_DESCRIPTOR_HEADER_SIZE) / HID_DESCRIPTOR_ENTRY_SIZE);
        for (size_t i = 0; i < count; i++) {
            const uint8_t* entry = descriptor + HID_DESCRIPTOR_HEADER_SIZE + i * HID_DESCRIPTOR_ENTRY_SIZE;
            if (entry[0] == DESCRIPTOR_TYPE_REPORT) {
                return static_cast<size_t>(entry[1] | (entry[2] << 8));
            }
        }
    }
    return 0;
}

void read_report_descriptor(UsbHostHid& context, const UsbInterfaceInfo& interface) {
    const size_t length = find_report_descriptor_length(context.interface, interface);
    if (length == 0) {
        return;
    }
    if (length > sizeof(context.report_descriptor)) {
        LOG_W(TAG, "%s: report descriptor of %u bytes is too long", context.interface->name, static_cast<unsigned>(length));
        return;
    }
    const UsbSetupPacket setup = {
        .request_type = REQUEST_TYPE_GET_INTERFACE_DESCRIPTOR,
        .request = REQUEST_GET_DESCRIPTOR,
        .value = static_cast<uint16_t>(DESCRIPTOR_TYPE_REPORT << 8),
        .index = context.interface_number,
        .length = static_cast<uint16_t>(length),
    };
    size_t received = 0;
    if (usb_host_control_transfer(context.interface, &setup, context.report_descriptor, &received, REQUEST_TIMEOUT) != ERROR_NONE) {
        LOG_W(TAG, "%s: failed to read the report descriptor", context.interface->name);
        return;
    }
    context.report_descriptor_length = received;
}

/** A class request without data. Devices may refuse the ones they don't support. */
void send_request(UsbHostHid& context, uint8_t request, uint16_t value) {
    const UsbSetupPacket setup = {
        .request_type = REQUEST_TYPE_CLASS_INTERFACE_OUT,
        .request = request,
        .value = value,
        .index = context.interface_number,
        .length = 0,
    };
    usb_host_control_transfer(context.interface, &setup, nullptr, nullptr, REQUEST_TIMEOUT);
}

error_t send_report(void* transport_context, HidReportType type, uint8_t report_id, const uint8_t* data, size_t length) {
    auto* context = static_cast<UsbHostHid*>(transport_context);
    if (length > MAX_REPORT_SIZE || type == HID_REPORT_INPUT) {
        return ERROR_INVALID_ARGUMENT;
    }
    // The data of a device with report ids starts with the id
    uint8_t report[MAX_REPORT_SIZE + 1];
    size_t offset = 0;
    if (report_id != 0) {
        report[0] = report_id;
        offset = 1;
    }
    memcpy(report + offset, data, length);
    const UsbSetupPacket setup = {
        .request_type = REQUEST_TYPE_CLASS_INTERFACE_OUT,
        .request = REQUEST_SET_REPORT,
        .value = static_cast<uint16_t>((type << 8) | report_id),
        .index = context->interface_number,
        .length = static_cast<uint16_t>(offset + length),
    };
    // HID drivers send reports from their input report handler, so this must not wait
    mutex_lock(&context->mutex);
    const error_t error = context->interface != nullptr
        ? usb_host_control_transfer(context->interface, &setup, report, nullptr, 0)
        : ERROR_INVALID_STATE;
    mutex_unlock(&context->mutex);
    return error;
}

const HidTransportApi HID_TRANSPORT_API = {
    .send_report = send_report,
};

void release_context(void* context) {
    tt::deleteObject(static_cast<UsbHostHid*>(context));
}

} // namespace

extern "C" {

static void pass_on_report(const UsbHostHid& context, const uint8_t* data, size_t length) {
    if (context.uses_report_ids) {
        hid_report_input(context.hid, data[0], data + 1, length - 1);
    } else {
        hid_report_input(context.hid, 0, data, length);
    }
}

/** @return the length of the input report that starts with this packet, or 0 when the report descriptor doesn't have it */
static size_t get_input_report_length(UsbHostHid& context, const uint8_t* data) {
    const uint8_t report_id = context.uses_report_ids ? data[0] : 0;
    if (context.known_report_length == 0 || context.known_report_id != report_id) {
        const size_t length = hid_descriptor_get_report_length(context.report_descriptor, context.report_descriptor_length, HID_REPORT_INPUT, report_id);
        context.known_report_id = report_id;
        context.known_report_length = length > 0 && context.uses_report_ids ? length + 1 : length;
    }
    return context.known_report_length;
}

/** A report that is longer than a packet arrives in full packets. It ends at its length, or with a packet that isn't full. */
static void on_data(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    auto* context = get_context(device);
    if (endpoint_address != context->endpoint || length == 0) {
        return;
    }
    const bool full = length >= context->max_packet_size;
    if (context->input_report_length == 0) {
        const size_t expected = full ? get_input_report_length(*context, data) : 0;
        if (expected <= length || expected > MAX_INPUT_REPORT_SIZE) {
            pass_on_report(*context, data, length);
            return;
        }
        context->input_report_expected = expected;
    }
    const size_t count = std::min(length, context->input_report_expected - context->input_report_length);
    memcpy(context->input_report + context->input_report_length, data, count);
    context->input_report_length += count;
    if (!full || context->input_report_length == context->input_report_expected) {
        const size_t report_length = context->input_report_length;
        context->input_report_length = 0;
        pass_on_report(*context, context->input_report, report_length);
    }
}

static void on_data_lost(Device* device, uint8_t endpoint_address) {
    auto* context = get_context(device);
    if (endpoint_address == context->endpoint) {
        context->input_report_length = 0;
    }
}

static error_t start_device(Device* device) {
    UsbHostInterface function;
    UsbHostDeviceInfo info;
    UsbInterfaceInfo interface;
    UsbEndpointInfo endpoint;
    if (usb_host_get_interface(device, &function) != ERROR_NONE || usb_host_get_info(device, &info) != ERROR_NONE) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (usb_host_find_interface(device, function.interface_number, 0, &interface) != ERROR_NONE ||
        usb_host_find_endpoint(device, &interface, USB_TRANSFER_INTERRUPT, true, &endpoint) != ERROR_NONE) {
        return ERROR_NOT_SUPPORTED;
    }

    auto* context = tt::newObject<UsbHostHid>();
    if (context == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    context->interface = device;
    context->interface_number = function.interface_number;
    context->endpoint = endpoint.address;
    context->max_packet_size = endpoint.max_packet_size;

    error_t error = usb_host_claim_interface(device, function.interface_number, 0);
    if (error != ERROR_NONE) {
        tt::deleteObject(context);
        return error;
    }

    read_report_descriptor(*context, interface);
    const bool has_report_descriptor = context->report_descriptor_length > 0;
    // Boot interfaces may still be in boot protocol. The report descriptor describes report protocol.
    // Without one, the boot protocol layout of the keyboard or mouse is used.
    if (interface.interface_subclass == SUBCLASS_BOOT) {
        send_request(*context, REQUEST_SET_PROTOCOL, has_report_descriptor ? PROTOCOL_REPORT : PROTOCOL_BOOT);
    }
    // Reports are only sent when they change
    send_request(*context, REQUEST_SET_IDLE, 0);

    if (has_report_descriptor) {
        context->config.report_descriptor = context->report_descriptor;
        context->config.report_descriptor_length = context->report_descriptor_length;
    } else if (interface.interface_protocol == PROTOCOL_MOUSE) {
        context->config.report_descriptor = BOOT_MOUSE_DESCRIPTOR;
        context->config.report_descriptor_length = sizeof(BOOT_MOUSE_DESCRIPTOR);
    }
    context->uses_report_ids = has_report_descriptor && hid_descriptor_uses_report_ids(context->report_descriptor, context->report_descriptor_length);
    context->config.info = { HID_BUS_USB, info.vendor_id, info.product_id, info.version };
    context->config.transport = &HID_TRANSPORT_API;
    context->config.transport_context = context;
    snprintf(context->name, sizeof(context->name), "%s_hid", device->name);
    error = device_create(device, context->name, &context->config, sizeof(context->config), &context->hid);
    if (error != ERROR_NONE) {
        usb_host_release_interface(device, function.interface_number);
        tt::deleteObject(context);
        return error;
    }
    device_set_release(context->hid, release_context, context);

    device_set_driver_data(device, context);
    // Reports only arrive once this function returned
    error = usb_host_endpoint_listen(device, endpoint.address, true);
    if (error == ERROR_NONE) {
        error = hid_device_add_start(context->hid);
    }
    if (error != ERROR_NONE) {
        device_set_driver_data(device, nullptr);
        usb_host_release_interface(device, function.interface_number);
        mutex_lock(&context->mutex);
        context->interface = nullptr;
        mutex_unlock(&context->mutex);
        device_destroy(context->hid);
        return error;
    }
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    auto* context = get_context(device);
    // No report is passed on once this returned
    usb_host_endpoint_listen(device, context->endpoint, false);
    const error_t error = device_stop_remove(context->hid);
    if (error != ERROR_NONE) {
        return error;
    }
    usb_host_release_interface(device, context->interface_number);
    device_set_driver_data(device, nullptr);
    // Reports that holders of the HID device send fail from now on
    mutex_lock(&context->mutex);
    context->interface = nullptr;
    mutex_unlock(&context->mutex);
    device_put(context->hid);
    return ERROR_NONE;
}

static const UsbHostDriverApi USB_HOST_HID_API = {
    .on_data = on_data,
    .on_data_lost = on_data_lost,
};

Driver usb_host_hid_driver = {
    .name = "usb_host_hid",
    .compatible = (const char*[]) { "usb,class:03", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &USB_HOST_HID_API,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

} // extern "C"
