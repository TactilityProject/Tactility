#include <tactility/drivers/usb_host_midi.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/legacy_event_subscription.hpp>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/time.h>

#include <cstdio>

#define TAG "usb_host_midi"

static EventChannel event_channel = { .name = "usb_midi", .max_size = sizeof(UsbMidiEvent), .internal = nullptr };

extern "C" {

const struct DeviceType USB_HOST_MIDI_TYPE = {
    .name = "usb-host-midi",
};

EventChannel* usb_midi_event_channel(void) {
    return &event_channel;
}

error_t usb_midi_event_emit(Device* device, const usb_midi_message_t* message) {
    const UsbMidiEvent event { .timestamp = get_micros_since_boot(), .message = *message };
    return event_emit(&event_channel, device, &event, sizeof(event));
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

error_t usb_midi_event_subscribe(UsbMidiEventSubscription* sub, TaskEventGroup* event_group, Device* device) {
    return legacy_event_subscribe(sub, &event_channel, device, event_group, USB_MIDI_EVENT_QUEUE_CAPACITY);
}

error_t usb_midi_event_unsubscribe(UsbMidiEventSubscription* sub) {
    return legacy_event_unsubscribe(sub, &event_channel);
}

error_t usb_midi_event_poll(UsbMidiEventSubscription* sub, UsbMidiEvent* out_event) {
    return legacy_event_poll(sub, out_event);
}

#pragma GCC diagnostic pop

} // extern "C"

// region Driver for MIDI Streaming interfaces

namespace {

constexpr size_t NAME_SIZE = 40;
constexpr size_t EVENT_PACKET_SIZE = 4;
// Code index numbers below this are reserved
constexpr uint8_t CODE_INDEX_FIRST = 0x02;

struct UsbHostMidi {
    Device* midi = nullptr;
    char name[NAME_SIZE] {};
    uint8_t interface_number = 0;
    uint8_t endpoint = 0;
};

} // namespace

extern "C" {

extern Driver usb_host_midi_device_driver;

static void on_data(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    auto* context = static_cast<UsbHostMidi*>(device_get_driver_data(device));
    if (endpoint_address != context->endpoint) {
        return;
    }
    // USB MIDI event packets: the cable and code index number, then up to 3 bytes of the MIDI message
    for (size_t i = 0; i + EVENT_PACKET_SIZE <= length; i += EVENT_PACKET_SIZE) {
        if ((data[i] & 0x0F) < CODE_INDEX_FIRST) {
            continue;
        }
        const usb_midi_message_t message = {
            .cable = static_cast<uint8_t>(data[i] >> 4),
            .status = data[i + 1],
            .data1 = data[i + 2],
            .data2 = data[i + 3],
        };
        usb_midi_event_emit(context->midi, &message);
    }
}

static error_t add_midi_device(UsbHostMidi& context, Device* parent) {
    snprintf(context.name, sizeof(context.name), "%s_midi", parent->name);
    return device_create_child(parent, context.name, &usb_host_midi_device_driver, &context.midi);
}

static error_t start_device(Device* device) {
    UsbHostInterface function;
    UsbInterfaceInfo interface;
    UsbEndpointInfo endpoint;
    if (usb_host_get_interface(device, &function) != ERROR_NONE) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (usb_host_find_interface(device, function.interface_number, 0, &interface) != ERROR_NONE ||
        (usb_host_find_endpoint(device, &interface, USB_TRANSFER_BULK, true, &endpoint) != ERROR_NONE &&
         usb_host_find_endpoint(device, &interface, USB_TRANSFER_INTERRUPT, true, &endpoint) != ERROR_NONE)) {
        return ERROR_NOT_SUPPORTED;
    }

    auto* context = tt::newObject<UsbHostMidi>();
    if (context == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    context->interface_number = function.interface_number;
    context->endpoint = endpoint.address;

    error_t error = usb_host_claim_interface(device, function.interface_number, 0);
    if (error != ERROR_NONE) {
        tt::deleteObject(context);
        return error;
    }
    device_set_driver_data(device, context);
    // Messages only arrive once this function returned
    error = usb_host_endpoint_listen(device, endpoint.address, true);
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
    usb_host_endpoint_listen(device, context->endpoint, false);
    const error_t error = device_destroy_child(&context->midi);
    if (error != ERROR_NONE) {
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

/** Gives the MIDI device its type. Messages come from the driver of its parent. */
Driver usb_host_midi_device_driver = {
    .name = "usb_host_midi_device",
    .compatible = (const char*[]) { nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = nullptr,
    .device_type = &USB_HOST_MIDI_TYPE,
    .internal = nullptr,
};

} // extern "C"

// endregion
