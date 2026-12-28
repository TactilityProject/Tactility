#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/midi.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/drivers/usb_midi_packet.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

#define TAG "usb_host_midi"

namespace {

constexpr size_t NAME_SIZE = 40;

// The size of a full speed bulk packet
constexpr size_t SEND_BUFFER_SIZE = 64;
constexpr TickType_t SEND_TIMEOUT = pdMS_TO_TICKS(500);
// Class-specific endpoint descriptor
constexpr uint8_t DESCRIPTOR_TYPE_CS_ENDPOINT = 0x25;
constexpr uint8_t DESCRIPTOR_SUBTYPE_MS_GENERAL = 0x01;

struct UsbHostMidi {
    Device* midi = nullptr;
    char name[NAME_SIZE] {};
    uint8_t interface_number = 0;
    /** 0 when the interface has no such endpoint */
    uint8_t in_endpoint = 0;
    uint8_t out_endpoint = 0;
    uint8_t input_cable_count = 0;
    uint8_t output_cable_count = 0;
    Mutex send_mutex {};
    MidiParser parsers[USB_MIDI_CABLE_COUNT] {};

    UsbHostMidi() { mutex_construct(&send_mutex); }
    ~UsbHostMidi() { mutex_destruct(&send_mutex); }
};

/** Collects event packets and sends them */
struct Sender {
    Device* interface;
    uint8_t endpoint;
    size_t length = 0;
    uint8_t buffer[SEND_BUFFER_SIZE] {};

    error_t flush() {
        if (length == 0) {
            return ERROR_NONE;
        }
        const size_t size = length;
        length = 0;
        return usb_host_transfer(interface, endpoint, buffer, size, nullptr, SEND_TIMEOUT);
    }

    static error_t write(void* context, const uint8_t packet[USB_MIDI_PACKET_SIZE]) {
        auto* sender = static_cast<Sender*>(context);
        memcpy(sender->buffer + sender->length, packet, USB_MIDI_PACKET_SIZE);
        sender->length += USB_MIDI_PACKET_SIZE;
        return sender->length == sizeof(sender->buffer) ? sender->flush() : ERROR_NONE;
    }
};

bool find_endpoint(Device* device, const UsbInterfaceInfo& interface, bool in, uint8_t* out_address) {
    UsbEndpointInfo endpoint;
    if (usb_host_find_endpoint(device, &interface, USB_TRANSFER_BULK, in, &endpoint) != ERROR_NONE &&
        usb_host_find_endpoint(device, &interface, USB_TRANSFER_INTERRUPT, in, &endpoint) != ERROR_NONE) {
        return false;
    }
    *out_address = endpoint.address;
    return true;
}

/** @return the number of cables of an endpoint: the embedded jacks in its class-specific descriptor, or 1 without one */
uint8_t get_cable_count(Device* device, const UsbInterfaceInfo& interface, uint8_t endpoint) {
    size_t length;
    const uint8_t* descriptors = usb_host_get_configuration_descriptor(device, &length);
    const uint8_t* descriptor = interface.descriptor;
    bool in_endpoint = false;
    while ((descriptor = usb_descriptor_next(descriptors, length, descriptor)) != nullptr && descriptor[1] != USB_DESCRIPTOR_TYPE_INTERFACE) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_ENDPOINT) {
            in_endpoint = descriptor[0] > 2 && descriptor[2] == endpoint;
        } else if (in_endpoint && descriptor[1] == DESCRIPTOR_TYPE_CS_ENDPOINT && descriptor[0] > 3 && descriptor[2] == DESCRIPTOR_SUBTYPE_MS_GENERAL) {
            return ::std::clamp<uint8_t>(descriptor[3], 1, USB_MIDI_CABLE_COUNT);
        }
    }
    return 1;
}

} // namespace

extern "C" {

extern Driver usb_host_midi_device_driver;

static void on_data(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    auto* context = static_cast<UsbHostMidi*>(device_get_driver_data(device));
    if (endpoint_address != context->in_endpoint) {
        return;
    }
    usb_midi_receive(context->parsers, context->midi, data, length);
}

static error_t add_midi_device(UsbHostMidi& context, Device* parent) {
    snprintf(context.name, sizeof(context.name), "%s_midi", parent->name);
    return device_create_child(parent, context.name, &usb_host_midi_device_driver, &context.midi);
}

static error_t start_device(Device* device) {
    UsbHostInterface function;
    UsbInterfaceInfo interface;
    if (usb_host_get_interface(device, &function) != ERROR_NONE) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (usb_host_find_interface(device, function.interface_number, 0, &interface) != ERROR_NONE) {
        return ERROR_NOT_SUPPORTED;
    }
    uint8_t in_endpoint = 0;
    uint8_t out_endpoint = 0;
    const bool has_input = find_endpoint(device, interface, true, &in_endpoint);
    const bool has_output = find_endpoint(device, interface, false, &out_endpoint);
    if (!has_input && !has_output) {
        return ERROR_NOT_SUPPORTED;
    }

    auto* context = tt::newObject<UsbHostMidi>();
    if (context == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    context->interface_number = function.interface_number;
    context->in_endpoint = in_endpoint;
    context->out_endpoint = out_endpoint;
    context->input_cable_count = has_input ? get_cable_count(device, interface, in_endpoint) : 0;
    context->output_cable_count = has_output ? get_cable_count(device, interface, out_endpoint) : 0;

    error_t error = usb_host_claim_interface(device, function.interface_number, 0);
    if (error != ERROR_NONE) {
        tt::deleteObject(context);
        return error;
    }
    device_set_driver_data(device, context);
    // Messages only arrive once this function returned
    if (has_input) {
        error = usb_host_endpoint_listen(device, in_endpoint, true);
    }
    if (error == ERROR_NONE) {
        error = add_midi_device(*context, device);
    }
    if (error != ERROR_NONE) {
        device_set_driver_data(device, nullptr);
        usb_host_release_interface(device, function.interface_number);
        tt::deleteObject(context);
        return error;
    }
    LOG_I(TAG, "%s connected", context->name);
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    auto* context = static_cast<UsbHostMidi*>(device_get_driver_data(device));
    // No message is emitted once this returned
    if (context->in_endpoint != 0) {
        usb_host_endpoint_listen(device, context->in_endpoint, false);
    }
    const error_t error = device_destroy_child(&context->midi);
    if (error != ERROR_NONE) {
        // The port stays in use
        if (context->in_endpoint != 0) {
            usb_host_endpoint_listen(device, context->in_endpoint, true);
        }
        return error;
    }
    usb_host_release_interface(device, context->interface_number);
    device_set_driver_data(device, nullptr);
    tt::deleteObject(context);
    return ERROR_NONE;
}

static const UsbHostDriverApi USB_HOST_MIDI_API = {
    .on_data = on_data,
};

Driver usb_host_midi_driver = {
    .name = "usb_host_midi",
    // Audio class, MIDI Streaming subclass
    .compatible = (const char*[]) { "usb,class:01.03", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &USB_HOST_MIDI_API,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

static error_t midi_device_get_info(Device* device, MidiInfo* out_info) {
    const auto* context = static_cast<UsbHostMidi*>(device_get_driver_data(device_get_parent(device)));
    *out_info = {
        .capabilities = (context->in_endpoint != 0 ? MIDI_CAPABILITY_INPUT : 0) | (context->out_endpoint != 0 ? MIDI_CAPABILITY_OUTPUT : 0),
        .input_cable_count = context->input_cable_count,
        .output_cable_count = context->output_cable_count,
    };
    return ERROR_NONE;
}

static error_t midi_device_send(Device* device, uint8_t cable, const uint8_t* data, size_t length) {
    Device* interface = device_get_parent(device);
    auto* context = static_cast<UsbHostMidi*>(device_get_driver_data(interface));
    Sender sender { .interface = interface, .endpoint = context->out_endpoint };
    mutex_lock(&context->send_mutex);
    error_t error = usb_midi_encode(cable, data, length, Sender::write, &sender);
    if (error == ERROR_NONE) {
        error = sender.flush();
    }
    mutex_unlock(&context->send_mutex);
    return error;
}

static const MidiApi USB_HOST_MIDI_DEVICE_API = {
    .get_info = midi_device_get_info,
    .send = midi_device_send,
};

/** The MIDI port. Its parent has the USB interface. */
Driver usb_host_midi_device_driver = {
    .name = "usb_host_midi_device",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &USB_HOST_MIDI_DEVICE_API,
    .device_type = &MIDI_TYPE,
    .internal = nullptr,
};

} // extern "C"
