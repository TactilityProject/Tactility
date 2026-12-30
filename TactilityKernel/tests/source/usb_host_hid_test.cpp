#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/hid.h>
#include <tactility/drivers/usb_host_device.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

namespace {

constexpr uint8_t EP_KEYBOARD_IN = 0x81;
constexpr uint8_t EP_MEDIA_IN = 0x82;
constexpr uint16_t GENERIC_VENDOR_ID = 0x1111;
constexpr uint16_t CAPTURE_VENDOR_ID = 0x2345;

constexpr uint8_t REQUEST_GET_DESCRIPTOR = 0x06;
constexpr uint8_t REQUEST_SET_REPORT = 0x09;
constexpr uint8_t REQUEST_SET_IDLE = 0x0A;
constexpr uint8_t REQUEST_SET_PROTOCOL = 0x0B;

// The keyboard of the HID specification (appendix E.6)
const uint8_t KEYBOARD_REPORT_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};

// Media keys with report id 3: a 16 bit Consumer usage
const uint8_t MEDIA_REPORT_DESCRIPTOR[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A,
    0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xC0,
};

const uint8_t KEYBOARD_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 1, 1, 0, 0xA0, 50,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 1, USB_CLASS_CODE_HID, 0x01, 0x01, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(KEYBOARD_REPORT_DESCRIPTOR), 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_KEYBOARD_IN, USB_TRANSFER_INTERRUPT, 8, 0, 10,
};

/** A boot keyboard as interface 0 and media keys as interface 1 */
const uint8_t COMPOSITE_KEYBOARD_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 2, 1, 0, 0xA0, 50,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 1, USB_CLASS_CODE_HID, 0x01, 0x01, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(KEYBOARD_REPORT_DESCRIPTOR), 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_KEYBOARD_IN, USB_TRANSFER_INTERRUPT, 8, 0, 10,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 1, 0, 1, USB_CLASS_CODE_HID, 0x00, 0x00, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(MEDIA_REPORT_DESCRIPTOR), 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_MEDIA_IN, USB_TRANSFER_INTERRUPT, 8, 0, 10,
};

/** A boot mouse whose HID descriptor lists no report descriptor */
const uint8_t BOOT_MOUSE_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 1, 1, 0, 0xA0, 50,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 1, USB_CLASS_CODE_HID, 0x01, 0x02, 0,
    6, 0x21, 0x11, 0x01, 0, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_KEYBOARD_IN, USB_TRANSFER_INTERRUPT, 4, 0, 10,
};

/** A HID interface that only has an OUT endpoint */
const uint8_t OUTPUT_ONLY_CONFIGURATION[] = {
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 1, 1, 0, 0xA0, 50,
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 1, USB_CLASS_CODE_HID, 0x00, 0x00, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(KEYBOARD_REPORT_DESCRIPTOR), 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, 0x01, USB_TRANSFER_INTERRUPT, 8, 0, 10,
};

// region Fake transport

struct ControlTransfer {
    UsbSetupPacket setup;
    std::vector<uint8_t> data;
    TickType_t timeout;
};

struct FakeTransport {
    // Report descriptors by interface number
    std::map<uint16_t, std::vector<uint8_t>> reportDescriptors;
    std::vector<ControlTransfer> controlTransfers;
    std::vector<uint8_t> claimed;
    std::vector<uint8_t> released;
    std::vector<uint8_t> listening;
    bool claimFails = false;

    const ControlTransfer* findRequest(uint8_t request, uint16_t index) const {
        for (const auto& transfer : controlTransfers) {
            if (transfer.setup.request == request && transfer.setup.index == index) {
                return &transfer;
            }
        }
        return nullptr;
    }

    bool isListening(uint8_t endpoint) const {
        return std::find(listening.begin(), listening.end(), endpoint) != listening.end();
    }
};

error_t fakeControlTransfer(void* context, const UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t timeout) {
    auto* transport = static_cast<FakeTransport*>(context);
    const bool is_in = (setup->request_type & USB_DIRECTION_IN) != 0;
    ControlTransfer transfer = { *setup, {}, timeout };
    if (!is_in && setup->length > 0) {
        transfer.data.assign(data, data + setup->length);
    }
    transport->controlTransfers.push_back(transfer);

    size_t length = 0;
    if (is_in) {
        auto entry = transport->reportDescriptors.find(setup->index);
        if (setup->request != REQUEST_GET_DESCRIPTOR || entry == transport->reportDescriptors.end()) {
            return ERROR_RESOURCE;
        }
        length = std::min<size_t>(entry->second.size(), setup->length);
        memcpy(data, entry->second.data(), length);
    }
    if (out_length != nullptr) {
        *out_length = length;
    }
    return ERROR_NONE;
}

error_t fakeClaimInterface(void* context, uint8_t interface_number, uint8_t) {
    auto* transport = static_cast<FakeTransport*>(context);
    if (transport->claimFails) {
        return ERROR_RESOURCE_BUSY;
    }
    transport->claimed.push_back(interface_number);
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
    Device* device = nullptr;

    /** Creates the USB device and adds and starts it. The device stays when this fails. */
    error_t addStart() {
        REQUIRE_EQ(device_create(nullptr, "usbhid", &config, sizeof(config), &device), ERROR_NONE);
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

    UsbDevice(uint16_t vendorId, const uint8_t* configuration, size_t length) {
        config.info = {
            .vendor_id = vendorId,
            .product_id = 0x5678,
            .version = 0x0264,
            .device_class = 0,
            .device_subclass = 0,
            .device_protocol = 0,
            .speed = USB_HOST_SPEED_LOW,
            .address = 1,
        };
        config.configuration_descriptor = configuration;
        config.configuration_descriptor_length = length;
        config.transport = &fakeTransportApi;
        config.transport_context = &transport;
    }

    void setReportDescriptor(uint16_t interfaceNumber, const uint8_t* descriptor, size_t length) {
        transport.reportDescriptors[interfaceNumber].assign(descriptor, descriptor + length);
    }
};

// endregion

// region HID driver that records its input reports

struct InputReport {
    Device* device;
    uint8_t reportId;
    std::vector<uint8_t> data;
};

std::vector<InputReport> inputReports;

void captureInputReport(Device* device, uint8_t report_id, const uint8_t* data, size_t length) {
    inputReports.push_back({ device, report_id, std::vector<uint8_t>(data, data + length) });
}

const HidDriverApi captureApi = {
    .on_input_report = captureInputReport,
};

Driver captureDriver = {
    .name = "test_usb_hid_capture",
    .compatible = (const char*[]) { "hid,2345", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &captureApi,
    .device_type = &HID_DEVICE_TYPE,
    .internal = nullptr,
};

struct CaptureDriverGuard {
    CaptureDriverGuard() {
        inputReports.clear();
        REQUIRE_EQ(driver_construct_add(&captureDriver), ERROR_NONE);
    }
    ~CaptureDriverGuard() { driver_remove_destruct(&captureDriver); }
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

} // namespace

TEST_CASE("A USB keyboard becomes a HID device with its report descriptor") {
    UsbDevice usb(GENERIC_VENDOR_ID, KEYBOARD_CONFIGURATION, sizeof(KEYBOARD_CONFIGURATION));
    usb.setReportDescriptor(0, KEYBOARD_REPORT_DESCRIPTOR, sizeof(KEYBOARD_REPORT_DESCRIPTOR));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);

    REQUIRE_EQ(usb.transport.claimed.size(), 1);
    CHECK_EQ(usb.transport.claimed[0], 0);
    CHECK(usb.transport.isListening(EP_KEYBOARD_IN));

    const ControlTransfer* get_descriptor = usb.transport.findRequest(REQUEST_GET_DESCRIPTOR, 0);
    REQUIRE_NE(get_descriptor, nullptr);
    CHECK_EQ(get_descriptor->setup.request_type, 0x81);
    CHECK_EQ(get_descriptor->setup.value, 0x2200);
    CHECK_EQ(get_descriptor->setup.length, sizeof(KEYBOARD_REPORT_DESCRIPTOR));
    // A boot interface is switched to the protocol that the report descriptor describes
    const ControlTransfer* set_protocol = usb.transport.findRequest(REQUEST_SET_PROTOCOL, 0);
    REQUIRE_NE(set_protocol, nullptr);
    CHECK_EQ(set_protocol->setup.request_type, 0x21);
    CHECK_EQ(set_protocol->setup.value, 1);
    const ControlTransfer* set_idle = usb.transport.findRequest(REQUEST_SET_IDLE, 0);
    REQUIRE_NE(set_idle, nullptr);
    CHECK_EQ(set_idle->setup.value, 0);

    Device* hid = findDevice("usbhid.0_hid");
    REQUIRE_NE(hid, nullptr);
    CHECK_EQ(device_get_parent(hid), findDevice("usbhid.0"));
    HidInfo info;
    REQUIRE_EQ(hid_get_info(hid, &info), ERROR_NONE);
    CHECK_EQ(info.bus, HID_BUS_USB);
    CHECK_EQ(info.vendor_id, GENERIC_VENDOR_ID);
    CHECK_EQ(info.product_id, 0x5678);
    CHECK_EQ(info.version, 0x0264);
    const uint8_t* descriptor = nullptr;
    size_t descriptor_length = 0;
    REQUIRE_EQ(hid_get_report_descriptor(hid, &descriptor, &descriptor_length), ERROR_NONE);
    REQUIRE_EQ(descriptor_length, sizeof(KEYBOARD_REPORT_DESCRIPTOR));
    CHECK_EQ(memcmp(descriptor, KEYBOARD_REPORT_DESCRIPTOR, descriptor_length), 0);
    // The generic HID driver adds the keyboard
    CHECK_NE(findDevice("usbhid.0_hid_keyboard"), nullptr);

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
    CHECK_FALSE(usb.transport.isListening(EP_KEYBOARD_IN));
    REQUIRE_EQ(usb.transport.released.size(), 1);
    CHECK_EQ(usb.transport.released[0], 0);
    CHECK_EQ(findDevice("usbhid.0_hid_keyboard"), nullptr);
    CHECK_EQ(findDevice("usbhid.0_hid"), nullptr);
    CHECK_EQ(findDevice("usbhid.0"), nullptr);
}

TEST_CASE("Each HID interface of a USB device gets a HID device, and reports go to the right one") {
    CaptureDriverGuard capture;
    UsbDevice usb(CAPTURE_VENDOR_ID, COMPOSITE_KEYBOARD_CONFIGURATION, sizeof(COMPOSITE_KEYBOARD_CONFIGURATION));
    usb.setReportDescriptor(0, KEYBOARD_REPORT_DESCRIPTOR, sizeof(KEYBOARD_REPORT_DESCRIPTOR));
    usb.setReportDescriptor(1, MEDIA_REPORT_DESCRIPTOR, sizeof(MEDIA_REPORT_DESCRIPTOR));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);

    Device* keyboard = findDevice("usbhid.0_hid");
    Device* media = findDevice("usbhid.1_hid");
    REQUIRE_NE(keyboard, nullptr);
    REQUIRE_NE(media, nullptr);
    CHECK_EQ(device_get_driver(keyboard), &captureDriver);
    CHECK(usb.transport.isListening(EP_KEYBOARD_IN));
    CHECK(usb.transport.isListening(EP_MEDIA_IN));
    // Only boot interfaces have a protocol to select
    CHECK_NE(usb.transport.findRequest(REQUEST_SET_PROTOCOL, 0), nullptr);
    CHECK_EQ(usb.transport.findRequest(REQUEST_SET_PROTOCOL, 1), nullptr);
    const uint8_t* descriptor = nullptr;
    size_t descriptor_length = 0;
    REQUIRE_EQ(hid_get_report_descriptor(media, &descriptor, &descriptor_length), ERROR_NONE);
    CHECK_EQ(descriptor_length, sizeof(MEDIA_REPORT_DESCRIPTOR));

    SUBCASE("a report of a device without report ids is passed on as it is") {
        const uint8_t report[] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };
        usb_host_device_receive(usb.device, EP_KEYBOARD_IN, report, sizeof(report));
        REQUIRE_EQ(inputReports.size(), 1);
        CHECK_EQ(inputReports[0].device, keyboard);
        CHECK_EQ(inputReports[0].reportId, 0);
        CHECK_EQ(inputReports[0].data, std::vector<uint8_t>(report, report + sizeof(report)));
    }

    SUBCASE("the report id is taken off a report of a device with report ids") {
        const uint8_t report[] = { 0x03, 0xE9, 0x00 };
        usb_host_device_receive(usb.device, EP_MEDIA_IN, report, sizeof(report));
        REQUIRE_EQ(inputReports.size(), 1);
        CHECK_EQ(inputReports[0].device, media);
        CHECK_EQ(inputReports[0].reportId, 3);
        CHECK_EQ(inputReports[0].data, std::vector<uint8_t>({ 0xE9, 0x00 }));
    }

    SUBCASE("an output report is queued as a SET_REPORT request") {
        usb.transport.controlTransfers.clear();
        const uint8_t leds[] = { 0x02 };
        REQUIRE_EQ(hid_send_report(keyboard, HID_REPORT_OUTPUT, 0, leds, sizeof(leds)), ERROR_NONE);
        REQUIRE_EQ(usb.transport.controlTransfers.size(), 1);
        const ControlTransfer& transfer = usb.transport.controlTransfers[0];
        CHECK_EQ(transfer.setup.request_type, 0x21);
        CHECK_EQ(transfer.setup.request, REQUEST_SET_REPORT);
        CHECK_EQ(transfer.setup.value, 0x0200);
        CHECK_EQ(transfer.setup.index, 0);
        CHECK_EQ(transfer.data, std::vector<uint8_t>({ 0x02 }));
        // HID drivers send reports from their input report handler
        CHECK_EQ(transfer.timeout, 0);
    }

    SUBCASE("a report with a report id is sent with the id in front") {
        usb.transport.controlTransfers.clear();
        const uint8_t feature[] = { 0xAA, 0xBB };
        REQUIRE_EQ(hid_send_report(media, HID_REPORT_FEATURE, 3, feature, sizeof(feature)), ERROR_NONE);
        REQUIRE_EQ(usb.transport.controlTransfers.size(), 1);
        const ControlTransfer& transfer = usb.transport.controlTransfers[0];
        CHECK_EQ(transfer.setup.value, 0x0303);
        CHECK_EQ(transfer.setup.index, 1);
        CHECK_EQ(transfer.data, std::vector<uint8_t>({ 0x03, 0xAA, 0xBB }));
    }

    SUBCASE("an output report that is too long is refused") {
        usb.transport.controlTransfers.clear();
        const uint8_t report[65] = {};
        CHECK_EQ(hid_send_report(keyboard, HID_REPORT_OUTPUT, 0, report, sizeof(report)), ERROR_INVALID_ARGUMENT);
        CHECK(usb.transport.controlTransfers.empty());
    }

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
    CHECK(usb.transport.listening.empty());
    CHECK_EQ(usb.transport.released.size(), 2);
}

TEST_CASE("A report that is longer than a packet is passed on when all its packets arrived") {
    // Reports of 11 bytes with id 5, and of 7 bytes with id 6
    const uint8_t descriptor[] = {
        0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08,
        0x85, 0x05, 0x95, 0x0B, 0x09, 0x01, 0x81, 0x02,
        0x85, 0x06, 0x95, 0x07, 0x09, 0x01, 0x81, 0x02, 0xC0,
    };
    CaptureDriverGuard capture;
    std::vector<uint8_t> configuration(std::begin(COMPOSITE_KEYBOARD_CONFIGURATION), std::end(COMPOSITE_KEYBOARD_CONFIGURATION));
    // The report descriptor length of the HID descriptor of interface 1, which precedes the last endpoint
    uint8_t& descriptor_length = configuration[configuration.size() - 7 - 2];
    REQUIRE_EQ(descriptor_length, sizeof(MEDIA_REPORT_DESCRIPTOR));
    descriptor_length = sizeof(descriptor);
    UsbDevice usb(CAPTURE_VENDOR_ID, configuration.data(), configuration.size());
    usb.setReportDescriptor(0, KEYBOARD_REPORT_DESCRIPTOR, sizeof(KEYBOARD_REPORT_DESCRIPTOR));
    usb.setReportDescriptor(1, descriptor, sizeof(descriptor));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);
    auto receive = [&usb](const std::vector<uint8_t>& packet) {
        usb_host_device_receive(usb.device, EP_MEDIA_IN, packet.data(), packet.size());
    };

    receive({ 5, 1, 2, 3, 4, 5, 6, 7 });
    CHECK(inputReports.empty());
    receive({ 8, 9, 10, 11 });
    REQUIRE_EQ(inputReports.size(), 1);
    CHECK_EQ(inputReports[0].reportId, 5);
    CHECK_EQ(inputReports[0].data, std::vector<uint8_t>({ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 }));

    // A report whose first packet arrived before data was lost is dropped
    receive({ 5, 1, 2, 3, 4, 5, 6, 7 });
    usb_host_device_data_lost(usb.device, EP_MEDIA_IN);
    receive({ 5, 11, 10, 9, 8, 7, 6, 5 });
    CHECK_EQ(inputReports.size(), 1);
    receive({ 4, 3, 2, 1 });
    REQUIRE_EQ(inputReports.size(), 2);
    CHECK_EQ(inputReports[1].data, std::vector<uint8_t>({ 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1 }));
    inputReports.pop_back();

    // A report that fills one packet is complete
    receive({ 6, 1, 2, 3, 4, 5, 6, 7 });
    REQUIRE_EQ(inputReports.size(), 2);
    CHECK_EQ(inputReports[1].reportId, 6);
    CHECK_EQ(inputReports[1].data, std::vector<uint8_t>({ 1, 2, 3, 4, 5, 6, 7 }));

    // A packet that isn't full ends a report
    receive({ 5, 1, 2, 3, 4, 5, 6, 7 });
    receive({ 8 });
    receive({ 6, 9 });
    REQUIRE_EQ(inputReports.size(), 4);
    CHECK_EQ(inputReports[2].data, std::vector<uint8_t>({ 1, 2, 3, 4, 5, 6, 7, 8 }));
    CHECK_EQ(inputReports[3].reportId, 6);
    CHECK_EQ(inputReports[3].data, std::vector<uint8_t>({ 9 }));

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("A boot mouse without a report descriptor uses the boot protocol") {
    UsbDevice usb(GENERIC_VENDOR_ID, BOOT_MOUSE_CONFIGURATION, sizeof(BOOT_MOUSE_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);

    CHECK_EQ(usb.transport.findRequest(REQUEST_GET_DESCRIPTOR, 0), nullptr);
    const ControlTransfer* set_protocol = usb.transport.findRequest(REQUEST_SET_PROTOCOL, 0);
    REQUIRE_NE(set_protocol, nullptr);
    CHECK_EQ(set_protocol->setup.value, 0);

    Device* hid = findDevice("usbhid.0_hid");
    REQUIRE_NE(hid, nullptr);
    const uint8_t* descriptor = nullptr;
    size_t descriptor_length = 0;
    REQUIRE_EQ(hid_get_report_descriptor(hid, &descriptor, &descriptor_length), ERROR_NONE);
    CHECK_GT(descriptor_length, 0);
    CHECK_NE(findDevice("usbhid.0_hid_mouse"), nullptr);

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("A keyboard whose report descriptor can't be read uses the boot protocol") {
    UsbDevice usb(GENERIC_VENDOR_ID, KEYBOARD_CONFIGURATION, sizeof(KEYBOARD_CONFIGURATION));
    REQUIRE_EQ(usb.addStart(), ERROR_NONE);

    CHECK_NE(usb.transport.findRequest(REQUEST_GET_DESCRIPTOR, 0), nullptr);
    const ControlTransfer* set_protocol = usb.transport.findRequest(REQUEST_SET_PROTOCOL, 0);
    REQUIRE_NE(set_protocol, nullptr);
    CHECK_EQ(set_protocol->setup.value, 0);
    Device* hid = findDevice("usbhid.0_hid");
    REQUIRE_NE(hid, nullptr);
    const uint8_t* descriptor = nullptr;
    size_t descriptor_length = 0;
    CHECK_EQ(hid_get_report_descriptor(hid, &descriptor, &descriptor_length), ERROR_NOT_SUPPORTED);

    REQUIRE_EQ(usb.destroy(), ERROR_NONE);
}

TEST_CASE("A HID interface that can't be used gets no HID device") {
    SUBCASE("without an interrupt IN endpoint") {
        UsbDevice usb(GENERIC_VENDOR_ID, OUTPUT_ONLY_CONFIGURATION, sizeof(OUTPUT_ONLY_CONFIGURATION));
        REQUIRE_EQ(usb.addStart(), ERROR_NONE);
        CHECK_EQ(findDevice("usbhid.0"), nullptr);
        CHECK(usb.transport.claimed.empty());
        REQUIRE_EQ(usb.destroy(), ERROR_NONE);
    }

    SUBCASE("when the interface is claimed already") {
        UsbDevice usb(GENERIC_VENDOR_ID, KEYBOARD_CONFIGURATION, sizeof(KEYBOARD_CONFIGURATION));
        usb.transport.claimFails = true;
        REQUIRE_EQ(usb.addStart(), ERROR_NONE);
        CHECK_EQ(findDevice("usbhid.0"), nullptr);
        CHECK(usb.transport.controlTransfers.empty());
        REQUIRE_EQ(usb.destroy(), ERROR_NONE);
    }
}
