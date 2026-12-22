#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/drivers/usb_host_midi.h>

#include <algorithm>
#include <vector>

namespace {

constexpr uint8_t EP_MIDI_OUT = 0x01;
constexpr uint8_t EP_MIDI_IN = 0x81;
constexpr uint8_t EP_INTERRUPT_IN = 0x82;
constexpr uint8_t SUBCLASS_AUDIO_CONTROL = 0x01;
constexpr uint8_t SUBCLASS_MIDI_STREAMING = 0x03;

/** A MIDI keyboard: Audio Control as interface 0 and MIDI Streaming as interface 1 */
const uint8_t MIDI_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 2, 1, 0, 0x80, 50,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 0, USB_CLASS_CODE_AUDIO, SUBCLASS_AUDIO_CONTROL, 0x00, 0,
    9, 0x24, 0x01, 0x00, 0x01, 9, 0, 1, 1,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 1, 0, 2, USB_CLASS_CODE_AUDIO, SUBCLASS_MIDI_STREAMING, 0x00, 0,
    7, 0x24, 0x01, 0x00, 0x01, 7, 0,
    9, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_MIDI_OUT, USB_TRANSFER_BULK, 64, 0, 0, 0, 0,
    9, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_MIDI_IN, USB_TRANSFER_BULK, 64, 0, 0, 0, 0,
};

/** An audio interface: an association of Audio Control and MIDI Streaming, with an interrupt endpoint for MIDI */
const uint8_t ASSOCIATION_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 2, 1, 0, 0x80, 50,
    8, USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION, 0, 2, USB_CLASS_CODE_AUDIO, 0x00, 0x20, 0,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 0, USB_CLASS_CODE_AUDIO, SUBCLASS_AUDIO_CONTROL, 0x20, 0,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 1, 0, 1, USB_CLASS_CODE_AUDIO, SUBCLASS_MIDI_STREAMING, 0x00, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_INTERRUPT_IN, USB_TRANSFER_INTERRUPT, 64, 0, 1,
};

/** MIDI Streaming that can only receive from the host */
const uint8_t OUTPUT_ONLY_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 1, 1, 0, 0x80, 50,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 1, USB_CLASS_CODE_AUDIO, SUBCLASS_MIDI_STREAMING, 0x00, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_MIDI_OUT, USB_TRANSFER_BULK, 64, 0, 0,
};

// region Fake transport

struct FakeTransport {
    std::vector<uint8_t> claimed;
    std::vector<uint8_t> released;
    std::vector<uint8_t> listening;
};

error_t fakeControlTransfer(void*, const UsbSetupPacket*, uint8_t*, size_t*, TickType_t) {
    return ERROR_NOT_SUPPORTED;
}

error_t fakeClaimInterface(void* context, uint8_t interface_number, uint8_t) {
    static_cast<FakeTransport*>(context)->claimed.push_back(interface_number);
    return ERROR_NONE;
}

error_t fakeReleaseInterface(void* context, uint8_t interface_number) {
    static_cast<FakeTransport*>(context)->released.push_back(interface_number);
    return ERROR_NONE;
}

error_t fakeTransfer(void*, uint8_t, uint8_t*, size_t, size_t*, TickType_t) {
    return ERROR_NOT_SUPPORTED;
}

error_t fakeEndpointListen(void* context, uint8_t endpoint_address, bool enabled) {
    auto* transport = static_cast<FakeTransport*>(context);
    auto entry = std::find(transport->listening.begin(), transport->listening.end(), endpoint_address);
    if (enabled && entry == transport->listening.end()) {
        transport->listening.push_back(endpoint_address);
    } else if (!enabled && entry != transport->listening.end()) {
        transport->listening.erase(entry);
    }
    return ERROR_NONE;
}

error_t fakeClearHalt(void*, uint8_t) {
    return ERROR_NONE;
}

const UsbHostTransportApi fakeTransportApi = {
    .control_transfer = fakeControlTransfer,
    .claim_interface = fakeClaimInterface,
    .release_interface = fakeReleaseInterface,
    .transfer = fakeTransfer,
    .endpoint_listen = fakeEndpointListen,
    .clear_halt = fakeClearHalt,
};

struct UsbDevice {
    FakeTransport transport;
    UsbHostDeviceConfig config {};
    const char* deviceName = nullptr;
    Device* device = nullptr;

    /** Creates the USB device and adds and starts it. The device stays when this fails. */
    error_t addStart() {
        REQUIRE_EQ(device_create(nullptr, deviceName, &config, sizeof(config), &device), ERROR_NONE);
        return usb_host_device_add_start(device);
    }

    error_t destroy() {
        const error_t error = device_destroy(device);
        if (error == ERROR_NONE) {
            device = nullptr;
        }
        return error;
    }

    ~UsbDevice() {
        if (device != nullptr) {
            device_destroy(device);
        }
    }

    UsbDevice(const char* name, const uint8_t* configuration, size_t length) {
        config.info = {
            .vendor_id = 0x1234,
            .product_id = 0x5678,
            .version = 0x0100,
            .device_class = 0,
            .device_subclass = 0,
            .device_protocol = 0,
            .speed = USB_HOST_SPEED_FULL,
            .address = 1,
        };
        config.configuration_descriptor = configuration;
        config.configuration_descriptor_length = length;
        config.transport = &fakeTransportApi;
        config.transport_context = &transport;
        deviceName = name;
    }
};

// endregion

/** @return the device with the name, which the caller must not use after the USB device stopped */
Device* findDevice(const char* name) {
    Device* device = nullptr;
    if (device_get_by_name(name, &device) != ERROR_NONE) {
        return nullptr;
    }
    device_put(device);
    return device;
}

struct Subscription {
    TaskEventGroup group {};
    EventSubscription* subscription = nullptr;

    explicit Subscription(Device* device) {
        task_event_group_construct(&group);
        REQUIRE_EQ(event_subscribe_queue(usb_midi_event_channel(), device, &group, USB_MIDI_EVENT_QUEUE_CAPACITY, &subscription), ERROR_NONE);
    }

    ~Subscription() {
        event_unsubscribe(subscription);
        task_event_group_destruct(&group);
    }

    std::vector<usb_midi_message_t> take() {
        std::vector<usb_midi_message_t> messages;
        UsbMidiEvent event {};
        while (event_poll(subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            messages.push_back(event.message);
        }
        return messages;
    }
};

} // namespace

TEST_CASE("A MIDI Streaming interface becomes a USB MIDI device") {
    UsbDevice usb("usbmidi", MIDI_CONFIGURATION, sizeof(MIDI_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);

    // Audio Control has no driver
    CHECK_EQ(findDevice("usbmidi.0"), nullptr);
    REQUIRE_EQ(usb.transport.claimed.size(), 1);
    CHECK_EQ(usb.transport.claimed[0], 1);
    REQUIRE_EQ(usb.transport.listening.size(), 1);
    CHECK_EQ(usb.transport.listening[0], EP_MIDI_IN);

    Device* midi = findDevice("usbmidi.1_midi");
    REQUIRE_NE(midi, nullptr);
    CHECK_EQ(device_get_type(midi), &USB_HOST_MIDI_TYPE);
    CHECK(device_is_ready(midi));
    CHECK_EQ(device_get_parent(midi), findDevice("usbmidi.1"));
    Device* first = nullptr;
    REQUIRE_EQ(device_get_first_active_by_type(&USB_HOST_MIDI_TYPE, &first), ERROR_NONE);
    CHECK_EQ(first, midi);
    device_put(first);

    {
        Subscription subscription(midi);

        SUBCASE("every event packet of a transfer becomes a message") {
            // Note on and note off on cable 0, a control change on cable 1
            const uint8_t data[] = { 0x09, 0x90, 60, 100, 0x08, 0x80, 60, 0, 0x1B, 0xB1, 7, 127 };
            usb_host_device_receive(usb.device, EP_MIDI_IN, data, sizeof(data));
            const auto messages = subscription.take();
            REQUIRE_EQ(messages.size(), 3);
            CHECK_EQ(messages[0].cable, 0);
            CHECK_EQ(messages[0].status, 0x90);
            CHECK_EQ(messages[0].data1, 60);
            CHECK_EQ(messages[0].data2, 100);
            CHECK_EQ(messages[1].status, 0x80);
            CHECK_EQ(messages[2].cable, 1);
            CHECK_EQ(messages[2].status, 0xB1);
            CHECK_EQ(messages[2].data1, 7);
            CHECK_EQ(messages[2].data2, 127);
        }

        SUBCASE("reserved packets and an incomplete packet are left out") {
            const uint8_t data[] = { 0x00, 0, 0, 0, 0x01, 0, 0, 0, 0x09, 0x90, 64, 90, 0x09, 0x90 };
            usb_host_device_receive(usb.device, EP_MIDI_IN, data, sizeof(data));
            const auto messages = subscription.take();
            REQUIRE_EQ(messages.size(), 1);
            CHECK_EQ(messages[0].data1, 64);
        }

        SUBCASE("data of another endpoint is left out") {
            const uint8_t data[] = { 0x09, 0x90, 60, 100 };
            usb_host_device_receive(usb.device, EP_MIDI_OUT, data, sizeof(data));
            CHECK(subscription.take().empty());
        }
    }

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
    CHECK(usb.transport.listening.empty());
    REQUIRE_EQ(usb.transport.released.size(), 1);
    CHECK_EQ(usb.transport.released[0], 1);
    CHECK_EQ(findDevice("usbmidi.1_midi"), nullptr);
    CHECK_EQ(findDevice("usbmidi.1"), nullptr);
    Device* none = nullptr;
    CHECK_EQ(device_get_first_active_by_type(&USB_HOST_MIDI_TYPE, &none), ERROR_NOT_FOUND);
}

TEST_CASE("MIDI Streaming inside an interface association without a driver is used") {
    UsbDevice usb("usbmidi", ASSOCIATION_CONFIGURATION, sizeof(ASSOCIATION_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);

    CHECK_EQ(findDevice("usbmidi.0"), nullptr);
    Device* midi = findDevice("usbmidi.1_midi");
    REQUIRE_NE(midi, nullptr);
    // An interrupt endpoint is used when the interface has no bulk endpoint
    REQUIRE_EQ(usb.transport.listening.size(), 1);
    CHECK_EQ(usb.transport.listening[0], EP_INTERRUPT_IN);
    CHECK(usb_host_device_is_interface_bound(usb.device, 1));
    CHECK_FALSE(usb_host_device_is_interface_bound(usb.device, 0));

    // A rescan keeps the interface where it is
    CHECK_FALSE(usb_host_device_rescan(usb.device));
    CHECK_EQ(findDevice("usbmidi.1_midi"), midi);
    CHECK_EQ(usb.transport.claimed.size(), 1);

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("Two USB MIDI devices work at the same time") {
    UsbDevice first("usbmidia", MIDI_CONFIGURATION, sizeof(MIDI_CONFIGURATION));
    UsbDevice second("usbmidib", MIDI_CONFIGURATION, sizeof(MIDI_CONFIGURATION));
    REQUIRE_EQ(first.addStart(), ERROR_NONE);
    REQUIRE_EQ(second.addStart(), ERROR_NONE);
    Device* first_midi = findDevice("usbmidia.1_midi");
    Device* second_midi = findDevice("usbmidib.1_midi");
    REQUIRE_NE(first_midi, nullptr);
    REQUIRE_NE(second_midi, nullptr);

    {
        Subscription first_subscription(first_midi);
        Subscription second_subscription(second_midi);
        const uint8_t data[] = { 0x09, 0x90, 72, 80 };
        usb_host_device_receive(second.device, EP_MIDI_IN, data, sizeof(data));
        CHECK(first_subscription.take().empty());
        CHECK_EQ(second_subscription.take().size(), 1);
    }

    REQUIRE_EQ(first.destroy(), ERROR_NONE);
    CHECK_NE(findDevice("usbmidib.1_midi"), nullptr);
    REQUIRE_EQ(second.destroy(), ERROR_NONE);
}

TEST_CASE("A MIDI Streaming interface without an IN endpoint gets no MIDI device") {
    UsbDevice usb("usbmidi", OUTPUT_ONLY_CONFIGURATION, sizeof(OUTPUT_ONLY_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    CHECK_EQ(findDevice("usbmidi.0"), nullptr);
    CHECK(usb.transport.claimed.empty());
    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}
