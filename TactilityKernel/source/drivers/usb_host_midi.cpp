#include <tactility/drivers/usb_host_midi.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/time.h>

#include <cstdio>

#define TAG "usb_host_midi"

struct UsbMidiEventMutex {
    Mutex handle {};
    UsbMidiEventMutex() { mutex_construct(&handle); }
    ~UsbMidiEventMutex() { mutex_destruct(&handle); }
};

static UsbMidiEventSubscription* usb_midi_event_subscriptions = nullptr;
static UsbMidiEventMutex usb_midi_event_subscriptions_mutex;

extern "C" {

const struct DeviceType USB_HOST_MIDI_TYPE = {
    .name = "usb-host-midi",
};

error_t usb_midi_event_subscribe(UsbMidiEventSubscription* sub, TaskEventGroup* event_group, Device* device) {
    uint32_t bit;
    error_t claim_result = task_event_group_claim_bit(event_group, &bit);
    if (claim_result != ERROR_NONE) {
        return claim_result;
    }

    mutex_lock(&usb_midi_event_subscriptions_mutex.handle);

    // Avoid cyclic subscription list that would loop forever
    for (UsbMidiEventSubscription* existing = usb_midi_event_subscriptions; existing != nullptr; existing = existing->internal.next) {
        if (existing == sub) {
            mutex_unlock(&usb_midi_event_subscriptions_mutex.handle);
            task_event_group_release_bit(event_group, bit);
            return ERROR_INVALID_STATE;
        }
    }

    sub->bit = bit;
    sub->internal.device = device;
    sub->internal.event_group = event_group;
    sub->internal.head = 0;
    sub->internal.count = 0;
    sub->internal.next = usb_midi_event_subscriptions;
    usb_midi_event_subscriptions = sub;
    mutex_unlock(&usb_midi_event_subscriptions_mutex.handle);

    return ERROR_NONE;
}

error_t usb_midi_event_unsubscribe(UsbMidiEventSubscription* sub) {
    error_t result = ERROR_NOT_FOUND;

    mutex_lock(&usb_midi_event_subscriptions_mutex.handle);
    for (UsbMidiEventSubscription** link = &usb_midi_event_subscriptions; *link != nullptr; link = &(*link)->internal.next) {
        if (*link == sub) {
            *link = sub->internal.next;
            result = ERROR_NONE;
            break;
        }
    }
    mutex_unlock(&usb_midi_event_subscriptions_mutex.handle);

    if (result == ERROR_NONE) {
        task_event_group_release_bit(sub->internal.event_group, sub->bit);
    }

    return result;
}

error_t usb_midi_event_emit(Device* device, const usb_midi_message_t* message) {
    UsbMidiEvent stamped_event {};
    stamped_event.timestamp = get_micros_since_boot();
    stamped_event.message = *message;

    error_t result = ERROR_NOT_FOUND;

    mutex_lock(&usb_midi_event_subscriptions_mutex.handle);
    for (UsbMidiEventSubscription* sub = usb_midi_event_subscriptions; sub != nullptr; sub = sub->internal.next) {
        if (sub->internal.device != device) {
            continue;
        }

        if (sub->internal.count >= USB_MIDI_EVENT_QUEUE_CAPACITY) {
            result = ERROR_RESOURCE;
            continue;
        }

        uint8_t tail = (sub->internal.head + sub->internal.count) % USB_MIDI_EVENT_QUEUE_CAPACITY;
        sub->internal.queue[tail] = stamped_event;
        sub->internal.count++;
        if (result != ERROR_RESOURCE) {
            result = ERROR_NONE;
        }
        task_event_group_signal(sub->internal.event_group, sub->bit);
    }
    mutex_unlock(&usb_midi_event_subscriptions_mutex.handle);

    return result;
}

error_t usb_midi_event_poll(UsbMidiEventSubscription* sub, UsbMidiEvent* out_event) {
    mutex_lock(&usb_midi_event_subscriptions_mutex.handle);
    bool has_event = sub->internal.count > 0;
    if (has_event) {
        *out_event = sub->internal.queue[sub->internal.head];
        sub->internal.head = (sub->internal.head + 1) % USB_MIDI_EVENT_QUEUE_CAPACITY;
        sub->internal.count--;
    }
    mutex_unlock(&usb_midi_event_subscriptions_mutex.handle);
    return has_event ? ERROR_NONE : ERROR_TIMEOUT;
}

} // extern "C"

// region Driver for MIDI Streaming interfaces

namespace {

constexpr size_t NAME_SIZE = 40;
constexpr size_t EVENT_PACKET_SIZE = 4;
// Code index numbers below this are reserved
constexpr uint8_t CODE_INDEX_FIRST = 0x02;

struct UsbHostMidi {
    Device midi {};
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
        usb_midi_event_emit(&context->midi, &message);
    }
}

static error_t add_midi_device(UsbHostMidi& context, Device* parent) {
    snprintf(context.name, sizeof(context.name), "%s_midi", parent->name);
    context.midi.name = context.name;
    error_t error = device_construct(&context.midi);
    if (error != ERROR_NONE) {
        return error;
    }
    device_set_parent(&context.midi, parent);
    device_set_driver(&context.midi, &usb_host_midi_device_driver);
    error = device_add(&context.midi);
    if (error == ERROR_NONE) {
        error = device_start(&context.midi);
        if (error != ERROR_NONE) {
            device_remove(&context.midi);
        }
    }
    if (error != ERROR_NONE) {
        device_destruct(&context.midi);
    }
    return error;
}

/** @retval ERROR_RESOURCE_BUSY the device is removed, but a reference to it is held: call again after it was released */
static error_t remove_midi_device(UsbHostMidi& context) {
    if (device_is_added(&context.midi)) {
        error_t error = device_stop(&context.midi);
        if (error == ERROR_NONE) {
            error = device_remove(&context.midi);
        }
        if (error != ERROR_NONE) {
            return error;
        }
    }
    return device_destruct(&context.midi);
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
        if (context->midi.internal == nullptr) {
            tt::deleteObject(context);
        } else {
            // A task that got the MIDI device while it started still uses it, so its memory is kept
            LOG_E(TAG, "%s is still referenced", context->name);
        }
        return error;
    }
    LOG_I(TAG, "%s connected", context->name);
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    auto* context = static_cast<UsbHostMidi*>(device_get_driver_data(device));
    // No message is emitted once this returned
    usb_host_endpoint_listen(device, context->endpoint, false);
    // The MIDI device lives in the context, so it stays while a reference to it remains
    const error_t error = remove_midi_device(*context);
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
