#include "doctest.h"

#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/midi.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/drivers/usb_midi_packet.h>

#include <algorithm>
#include <atomic>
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
    5, 0x25, 0x01, 1, 1,
    9, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_MIDI_IN, USB_TRANSFER_BULK, 64, 0, 0, 0, 0,
    6, 0x25, 0x01, 2, 3, 4,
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
    std::vector<std::vector<uint8_t>> sent;
    error_t transferResult = ERROR_NONE;
    /** Makes transfers wait until it is false */
    std::atomic<bool> blocked { false };
    std::atomic<bool> waiting { false };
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

error_t fakeTransfer(void* context, uint8_t endpoint_address, uint8_t* data, size_t length, size_t*, TickType_t) {
    auto* transport = static_cast<FakeTransport*>(context);
    CHECK_EQ(endpoint_address, EP_MIDI_OUT);
    transport->sent.emplace_back(data, data + length);
    while (transport->blocked) {
        transport->waiting = true;
        vTaskDelay(1);
    }
    return transport->transferResult;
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
        REQUIRE_EQ(event_subscribe_queue(midi_event_channel(), device, &group, MIDI_EVENT_QUEUE_CAPACITY, &subscription), ERROR_NONE);
    }

    ~Subscription() {
        event_unsubscribe(subscription);
        task_event_group_destruct(&group);
    }

    std::vector<MidiEvent> take() {
        std::vector<MidiEvent> messages;
        MidiEvent event {};
        while (event_poll(subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            messages.push_back(event);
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
    CHECK_EQ(device_get_type(midi), &MIDI_TYPE);
    CHECK(device_is_ready(midi));
    CHECK_EQ(device_get_parent(midi), findDevice("usbmidi.1"));
    Device* first = nullptr;
    REQUIRE_EQ(device_get_first_active_by_type(&MIDI_TYPE, &first), ERROR_NONE);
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
    CHECK_EQ(device_get_first_active_by_type(&MIDI_TYPE, &none), ERROR_NOT_FOUND);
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

TEST_CASE("A USB MIDI device sends event packets") {
    UsbDevice usb("usbmidi", MIDI_CONFIGURATION, sizeof(MIDI_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    Device* midi = findDevice("usbmidi.1_midi");
    REQUIRE_NE(midi, nullptr);
    auto& sent = usb.transport.sent;

    MidiInfo info {};
    REQUIRE_EQ(midi_get_info(midi, &info), ERROR_NONE);
    CHECK_EQ(info.capabilities, MIDI_CAPABILITY_INPUT | MIDI_CAPABILITY_OUTPUT);
    CHECK_EQ(info.input_cable_count, 2);
    CHECK_EQ(info.output_cable_count, 1);

    SUBCASE("several messages go in one transfer") {
        const uint8_t data[] = { 0x90, 60, 100, 0xC1, 5, 0xF2, 1, 2, 0xF3, 3, 0xF6, 0xF8 };
        REQUIRE_EQ(midi_send(midi, 0, data, sizeof(data)), ERROR_NONE);
        REQUIRE_EQ(sent.size(), 1);
        CHECK_EQ(sent[0], std::vector<uint8_t> {
            0x09, 0x90, 60, 100, 0x0C, 0xC1, 5, 0, 0x03, 0xF2, 1, 2,
            0x02, 0xF3, 3, 0, 0x05, 0xF6, 0, 0, 0x0F, 0xF8, 0, 0
        });
    }

    SUBCASE("SysEx ends with the code index number for its last bytes") {
        const uint8_t one[] = { 0xF0, 1, 2, 0xF7 };
        const uint8_t two[] = { 0xF0, 1, 2, 3, 0xF7 };
        const uint8_t three[] = { 0xF0, 1, 0xF7 };
        REQUIRE_EQ(midi_send(midi, 0, one, sizeof(one)), ERROR_NONE);
        REQUIRE_EQ(midi_send(midi, 0, two, sizeof(two)), ERROR_NONE);
        REQUIRE_EQ(midi_send(midi, 0, three, sizeof(three)), ERROR_NONE);
        REQUIRE_EQ(sent.size(), 3);
        CHECK_EQ(sent[0], std::vector<uint8_t> { 0x04, 0xF0, 1, 2, 0x05, 0xF7, 0, 0 });
        CHECK_EQ(sent[1], std::vector<uint8_t> { 0x04, 0xF0, 1, 2, 0x06, 3, 0xF7, 0 });
        CHECK_EQ(sent[2], std::vector<uint8_t> { 0x07, 0xF0, 1, 0xF7 });
    }

    SUBCASE("a long SysEx message is split into transfers") {
        std::vector<uint8_t> data(100, 7);
        data.front() = 0xF0;
        data.back() = 0xF7;
        REQUIRE_EQ(midi_send(midi, 0, data.data(), data.size()), ERROR_NONE);
        // 34 event packets
        REQUIRE_EQ(sent.size(), 3);
        CHECK_EQ(sent[0].size(), 64);
        CHECK_EQ(sent[1].size(), 64);
        CHECK_EQ(sent[2].size(), 8);
        CHECK_EQ(sent[2][4], 0x05);
    }

    SUBCASE("a failed transfer ends the message") {
        usb.transport.transferResult = ERROR_TIMEOUT;
        std::vector<uint8_t> data(100, 7);
        data.front() = 0xF0;
        data.back() = 0xF7;
        CHECK_EQ(midi_send(midi, 0, data.data(), data.size()), ERROR_TIMEOUT);
        CHECK_EQ(sent.size(), 1);
    }

    SUBCASE("invalid messages and cables are refused") {
        const uint8_t note[] = { 0x90, 60, 100 };
        const uint8_t no_status[] = { 60, 100 };
        const uint8_t no_end[] = { 0xF0, 1, 2 };
        CHECK_EQ(midi_send(midi, 1, note, sizeof(note)), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(midi_send(midi, 0, note, 1), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(midi_send(midi, 0, note, 2), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(midi_send(midi, 0, no_status, sizeof(no_status)), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(midi_send(midi, 0, no_end, sizeof(no_end)), ERROR_INVALID_ARGUMENT);
        CHECK(sent.empty());
    }

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("A MIDI Streaming interface without an IN endpoint can only send") {
    UsbDevice usb("usbmidi", OUTPUT_ONLY_CONFIGURATION, sizeof(OUTPUT_ONLY_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    Device* midi = findDevice("usbmidi.0_midi");
    REQUIRE_NE(midi, nullptr);
    CHECK(usb.transport.listening.empty());
    MidiInfo info {};
    REQUIRE_EQ(midi_get_info(midi, &info), ERROR_NONE);
    CHECK_EQ(info.capabilities, MIDI_CAPABILITY_OUTPUT);
    CHECK_EQ(info.input_cable_count, 0);
    CHECK_EQ(info.output_cable_count, 1);
    const uint8_t data[] = { 0xFA };
    CHECK_EQ(midi_send(midi, 0, data, sizeof(data)), ERROR_NONE);
    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("A MIDI Streaming interface without an OUT endpoint can't send") {
    UsbDevice usb("usbmidi", ASSOCIATION_CONFIGURATION, sizeof(ASSOCIATION_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    Device* midi = findDevice("usbmidi.1_midi");
    REQUIRE_NE(midi, nullptr);
    const uint8_t data[] = { 0xFA };
    CHECK_EQ(midi_send(midi, 0, data, sizeof(data)), ERROR_NOT_SUPPORTED);
    CHECK(usb.transport.sent.empty());
    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("SysEx event packets become chunks per cable") {
    UsbDevice usb("usbmidi", MIDI_CONFIGURATION, sizeof(MIDI_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    Device* midi = findDevice("usbmidi.1_midi");
    REQUIRE_NE(midi, nullptr);
    EventSubscription* subscription = nullptr;
    REQUIRE_EQ(event_subscribe_queue(midi_sysex_event_channel(), midi, nullptr, 4, &subscription), ERROR_NONE);

    // The messages of two cables arrive interleaved
    const uint8_t data[] = { 0x04, 0xF0, 1, 2, 0x14, 0xF0, 11, 12, 0x05, 0xF7, 0, 0, 0x16, 13, 0xF7, 0 };
    usb_host_device_receive(usb.device, EP_MIDI_IN, data, sizeof(data));

    MidiSysexEvent event {};
    REQUIRE_EQ(event_poll(subscription, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.cable, 0);
    CHECK_EQ(event.flags, MIDI_SYSEX_FLAG_FIRST | MIDI_SYSEX_FLAG_LAST);
    CHECK_EQ(std::vector<uint8_t>(event.data, event.data + event.length), std::vector<uint8_t> { 0xF0, 1, 2, 0xF7 });
    REQUIRE_EQ(event_poll(subscription, nullptr, &event, sizeof(event), nullptr), ERROR_NONE);
    CHECK_EQ(event.cable, 1);
    CHECK_EQ(std::vector<uint8_t>(event.data, event.data + event.length), std::vector<uint8_t> { 0xF0, 11, 12, 13, 0xF7 });
    CHECK_EQ(event_poll(subscription, nullptr, &event, sizeof(event), nullptr), ERROR_TIMEOUT);

    event_unsubscribe(subscription);
    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("USB MIDI encoding reports an incomplete message") {
    const uint8_t data[] = { 0x90, 60, 100, 0x90, 62 };
    int packets = 0;
    CHECK_EQ(usb_midi_encode(0, data, sizeof(data), [](void* context, const uint8_t*) -> error_t {
        (*static_cast<int*>(context))++;
        return ERROR_NONE;
    }, &packets), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(packets, 1);
}

TEST_CASE("A USB MIDI device that can't stop during a transfer keeps receiving") {
    UsbDevice usb("usbmidi", MIDI_CONFIGURATION, sizeof(MIDI_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    Device* midi = findDevice("usbmidi.1_midi");
    REQUIRE_NE(midi, nullptr);

    usb.transport.blocked = true;
    Thread* sender = thread_alloc_full("midi_sender", 4096, [](void* context) -> int32_t {
        const uint8_t data[] = { 0xFA };
        return midi_send(static_cast<Device*>(context), 0, data, sizeof(data));
    }, midi, -1);
    REQUIRE_EQ(thread_start(sender), ERROR_NONE);
    while (!usb.transport.waiting) {
        vTaskDelay(1);
    }

    CHECK_EQ(usb.destroy(), ERROR_RESOURCE_BUSY);
    CHECK_EQ(usb.transport.listening, std::vector<uint8_t> { EP_MIDI_IN });
    CHECK_EQ(findDevice("usbmidi.1_midi"), midi);

    usb.transport.blocked = false;
    REQUIRE_EQ(thread_join(sender, portMAX_DELAY, 1), ERROR_NONE);
    thread_free(sender);
    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
    CHECK(usb.transport.listening.empty());
}
