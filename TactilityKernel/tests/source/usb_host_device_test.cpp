#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/usb_host_device.h>

#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

// region Fake transport

struct FakeTransport {
    UsbSetupPacket setup {};
    std::vector<uint8_t> controlResponse;
    uint8_t claimedInterface = 0xFF;
    uint8_t claimedAltSetting = 0xFF;
    uint8_t releasedInterface = 0xFF;
    uint8_t transferEndpoint = 0;
    std::vector<uint8_t> transferred;
    uint8_t listenEndpoint = 0;
    bool listening = false;
    uint8_t clearedEndpoint = 0;
};

error_t fakeControlTransfer(void* context, const UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->setup = *setup;
    size_t length = 0;
    if ((setup->request_type & USB_DIRECTION_IN) != 0) {
        length = transport->controlResponse.size() < setup->length ? transport->controlResponse.size() : setup->length;
        memcpy(data, transport->controlResponse.data(), length);
    }
    if (out_length != nullptr) {
        *out_length = length;
    }
    return ERROR_NONE;
}

error_t fakeClaimInterface(void* context, uint8_t interface_number, uint8_t alt_setting) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->claimedInterface = interface_number;
    transport->claimedAltSetting = alt_setting;
    return ERROR_NONE;
}

error_t fakeReleaseInterface(void* context, uint8_t interface_number) {
    static_cast<FakeTransport*>(context)->releasedInterface = interface_number;
    return ERROR_NONE;
}

error_t fakeTransfer(void* context, uint8_t endpoint_address, uint8_t* data, size_t length, size_t* out_length, TickType_t) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->transferEndpoint = endpoint_address;
    transport->transferred.assign(data, data + length);
    if (out_length != nullptr) {
        *out_length = length;
    }
    return ERROR_NONE;
}

error_t fakeEndpointListen(void* context, uint8_t endpoint_address, bool enabled) {
    auto* transport = static_cast<FakeTransport*>(context);
    transport->listenEndpoint = endpoint_address;
    transport->listening = enabled;
    return ERROR_NONE;
}

error_t fakeClearHalt(void* context, uint8_t endpoint_address) {
    static_cast<FakeTransport*>(context)->clearedEndpoint = endpoint_address;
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

// endregion

// region Drivers

struct DriverLog {
    Device* device = nullptr;
    uint8_t endpoint = 0;
    std::vector<uint8_t> data;
    int startCount = 0;
    int stopCount = 0;
};

DriverLog productLog;
DriverLog cdcLog;
DriverLog keyboardLog;
bool cdcStartFails = false;
bool productStartFails = false;
// A failing start takes a reference to its device, like a task that found the device meanwhile
Device* heldDevice = nullptr;
bool holdFailedDevice = false;

template <DriverLog* log>
void onData(Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length) {
    log->device = device;
    log->endpoint = endpoint_address;
    log->data.assign(data, data + length);
}

template <DriverLog* log>
error_t stopDevice(Device*) {
    log->stopCount++;
    return ERROR_NONE;
}

template <DriverLog* log>
error_t startDevice(Device* device) {
    log->device = device;
    log->startCount++;
    return ERROR_NONE;
}

error_t failStart(Device* device) {
    if (holdFailedDevice && heldDevice == nullptr && device_get(device) == ERROR_NONE) {
        heldDevice = device;
    }
    return ERROR_NOT_SUPPORTED;
}

error_t startCdcDevice(Device* device) {
    return cdcStartFails ? failStart(device) : startDevice<&cdcLog>(device);
}

error_t startProductDevice(Device* device) {
    return productStartFails ? failStart(device) : startDevice<&productLog>(device);
}

const UsbHostDriverApi productApi = { .on_data = onData<&productLog> };
const UsbHostDriverApi cdcApi = { .on_data = onData<&cdcLog> };
const UsbHostDriverApi keyboardApi = { .on_data = onData<&keyboardLog> };
const UsbHostDriverApi unusedApi = { .on_data = nullptr };

Driver productDriver = {
    .name = "test_usb_product",
    .compatible = (const char*[]) { "usb,1a86:7523", nullptr },
    .start_device = startProductDevice,
    .stop_device = stopDevice<&productLog>,
    .api = &productApi,
    .device_type = &USB_HOST_DEVICE_TYPE,
    .internal = nullptr,
};

Driver cdcDriver = {
    .name = "test_usb_cdc",
    .compatible = (const char*[]) { "usb,class:02", nullptr },
    .start_device = startCdcDevice,
    .stop_device = stopDevice<&cdcLog>,
    .api = &cdcApi,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

Driver cdcDataDriver = {
    .name = "test_usb_cdc_data",
    .compatible = (const char*[]) { "usb,class:0a", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &unusedApi,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

Driver hidDriver = {
    .name = "test_usb_hid",
    .compatible = (const char*[]) { "usb,class:10", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &unusedApi,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

Driver bootHidDriver = {
    .name = "test_usb_boot_hid",
    .compatible = (const char*[]) { "usb,class:10.01", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &unusedApi,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

Driver keyboardDriver = {
    .name = "test_usb_keyboard",
    .compatible = (const char*[]) { "usb,class:10.01.01", nullptr },
    .start_device = startDevice<&keyboardLog>,
    .stop_device = stopDevice<&keyboardLog>,
    .api = &keyboardApi,
    .device_type = &USB_HOST_INTERFACE_TYPE,
    .internal = nullptr,
};

// A driver for whole devices can't take an interface
Driver wrongTypeDriver = {
    .name = "test_usb_wrong_type",
    .compatible = (const char*[]) { "usb,class:ff", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .api = &unusedApi,
    .device_type = &USB_HOST_DEVICE_TYPE,
    .internal = nullptr,
};

struct DriverFixture {
    std::vector<Driver*> drivers;

    DriverFixture(std::initializer_list<Driver*> list) : drivers(list) {
        productLog = {};
        cdcLog = {};
        keyboardLog = {};
        cdcStartFails = false;
        productStartFails = false;
        heldDevice = nullptr;
        holdFailedDevice = false;
        for (Driver* driver : drivers) {
            REQUIRE_EQ(driver_construct_add(driver), ERROR_NONE);
        }
    }

    ~DriverFixture() {
        for (Driver* driver : drivers) {
            driver_remove_destruct(driver);
        }
    }
};

// endregion

// region USB device

// The kernel has a driver for the HID class, which would take the keyboard
constexpr uint8_t CLASS_WITHOUT_KERNEL_DRIVER = 0x10;
constexpr uint8_t EP_CDC_NOTIFY = 0x83;
constexpr uint8_t EP_CDC_IN = 0x81;
constexpr uint8_t EP_CDC_OUT = 0x02;
constexpr uint8_t EP_KEYBOARD_IN = 0x84;
constexpr uint8_t EP_VENDOR_OUT = 0x05;
constexpr uint8_t EP_VENDOR_IN = 0x85;

/**
 * CDC ACM as an association of interfaces 0 and 1, a boot keyboard as interface 2
 * and a vendor specific interface 3 with two alternate settings
 */
const uint8_t COMPOSITE_CONFIGURATION[] = {
    // Configuration
    9, USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 0, 4, 1, 0, 0x80, 50,
    // Interface association: interfaces 0 and 1, CDC ACM
    8, USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION, 0, 2, USB_CLASS_CODE_CDC, 0x02, 0x01, 0,
    // Interface 0: CDC communication, with a class specific descriptor
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 0, 0, 1, USB_CLASS_CODE_CDC, 0x02, 0x01, 4,
    5, 0x24, 0x00, 0x10, 0x01,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_CDC_NOTIFY, USB_TRANSFER_INTERRUPT, 8, 0, 16,
    // Interface 1: CDC data
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 1, 0, 2, USB_CLASS_CODE_CDC_DATA, 0x00, 0x00, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_CDC_OUT, USB_TRANSFER_BULK, 64, 0, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_CDC_IN, USB_TRANSFER_BULK, 64, 0, 0,
    // Interface 2: boot keyboard
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 2, 0, 1, CLASS_WITHOUT_KERNEL_DRIVER, 0x01, 0x01, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, 63, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_KEYBOARD_IN, USB_TRANSFER_INTERRUPT, 8, 0, 10,
    // Interface 3, alternate setting 0: vendor specific
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 3, 0, 1, USB_CLASS_CODE_VENDOR_SPECIFIC, 0x00, 0x00, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_VENDOR_OUT, USB_TRANSFER_BULK, 64, 0, 0,
    // Interface 3, alternate setting 1: high bandwidth interrupt endpoint of 1024 bytes
    9, USB_DESCRIPTOR_TYPE_INTERFACE, 3, 1, 1, USB_CLASS_CODE_VENDOR_SPECIFIC, 0x00, 0x00, 0,
    7, USB_DESCRIPTOR_TYPE_ENDPOINT, EP_VENDOR_IN, USB_TRANSFER_INTERRUPT, 0x00, 0x0C, 1,
};

struct UsbDevice {
    FakeTransport transport;
    UsbHostDeviceConfig config {};
    Device device {};

    UsbDevice(uint16_t vendorId, uint16_t productId, const uint8_t* configuration, size_t length) {
        config.info = {
            .vendor_id = vendorId,
            .product_id = productId,
            .version = 0x0264,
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
        device.name = "usbtest";
        device.config = &config;
    }

    UsbDevice() : UsbDevice(0x1234, 0x5678, COMPOSITE_CONFIGURATION, sizeof(COMPOSITE_CONFIGURATION)) {}
};

/** @return the child device with the name, which the caller must not use after the USB device stopped */
Device* findChild(const char* name) {
    Device* child = nullptr;
    if (device_get_by_name(name, &child) != ERROR_NONE) {
        return nullptr;
    }
    device_put(child);
    return child;
}

// endregion

} // namespace

TEST_CASE("usb_descriptor_next walks the descriptors and stops at an invalid length") {
    const uint8_t descriptors[] = { 2, 0x10, 3, 0x11, 0xAA, 2, 0x12 };
    const uint8_t* first = usb_descriptor_next(descriptors, sizeof(descriptors), nullptr);
    REQUIRE_EQ(first, descriptors);
    const uint8_t* second = usb_descriptor_next(descriptors, sizeof(descriptors), first);
    REQUIRE_EQ(second, descriptors + 2);
    const uint8_t* third = usb_descriptor_next(descriptors, sizeof(descriptors), second);
    REQUIRE_EQ(third, descriptors + 5);
    CHECK_EQ(usb_descriptor_next(descriptors, sizeof(descriptors), third), nullptr);

    CHECK_EQ(usb_descriptor_next(descriptors, 0, nullptr), nullptr);
    // The last descriptor is longer than the data that is left
    CHECK_EQ(usb_descriptor_next(descriptors, sizeof(descriptors) - 1, second), nullptr);
    // A single byte is left
    CHECK_EQ(usb_descriptor_next(descriptors, 3, first), nullptr);
    const uint8_t zero_length[] = { 2, 0x10, 0, 0x11 };
    CHECK_EQ(usb_descriptor_next(zero_length, sizeof(zero_length), zero_length), nullptr);
    const uint8_t too_short[] = { 2, 0x10, 1, 0x11 };
    CHECK_EQ(usb_descriptor_next(too_short, sizeof(too_short), too_short), nullptr);
}

TEST_CASE("usb_host_device_add_start binds the driver of the vendor and product id to the whole device") {
    DriverFixture drivers({ &productDriver, &cdcDriver, &keyboardDriver });
    UsbDevice usb(0x1a86, 0x7523, COMPOSITE_CONFIGURATION, sizeof(COMPOSITE_CONFIGURATION));
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK_EQ(device_get_driver(&usb.device), &productDriver);
    CHECK_EQ(device_get_type(&usb.device), &USB_HOST_DEVICE_TYPE);
    CHECK_EQ(findChild("usbtest.0"), nullptr);
    CHECK_EQ(findChild("usbtest.2"), nullptr);
    CHECK_EQ(cdcLog.startCount, 0);

    const uint8_t data[] = { 1, 2, 3 };
    usb_host_device_receive(&usb.device, EP_CDC_IN, data, sizeof(data));
    CHECK_EQ(productLog.device, &usb.device);
    CHECK_EQ(productLog.endpoint, EP_CDC_IN);
    CHECK_EQ(productLog.data, std::vector<uint8_t>({ 1, 2, 3 }));

    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    CHECK_EQ(productLog.stopCount, 1);
}

TEST_CASE("usb_host_device_add_start adds a child per function with a driver") {
    DriverFixture drivers({ &cdcDriver, &hidDriver, &keyboardDriver, &bootHidDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK_EQ(device_get_type(&usb.device), &USB_HOST_DEVICE_TYPE);

    Device* cdc = findChild("usbtest.0");
    REQUIRE_NE(cdc, nullptr);
    CHECK_EQ(device_get_driver(cdc), &cdcDriver);
    CHECK_EQ(device_get_parent(cdc), &usb.device);
    CHECK_EQ(device_get_type(cdc), &USB_HOST_INTERFACE_TYPE);
    UsbHostInterface function {};
    REQUIRE_EQ(usb_host_get_interface(cdc, &function), ERROR_NONE);
    CHECK_EQ(function.interface_number, 0);
    CHECK_EQ(function.interface_count, 2);
    CHECK_EQ(function.function_class, USB_CLASS_CODE_CDC);
    CHECK_EQ(function.function_subclass, 0x02);
    CHECK_EQ(function.function_protocol, 0x01);

    // The data interface belongs to the association, and the vendor specific interface has no driver
    CHECK_EQ(findChild("usbtest.1"), nullptr);
    CHECK_EQ(findChild("usbtest.3"), nullptr);

    // The driver for class, subclass and protocol is preferred
    Device* keyboard = findChild("usbtest.2");
    REQUIRE_NE(keyboard, nullptr);
    CHECK_EQ(device_get_driver(keyboard), &keyboardDriver);
    REQUIRE_EQ(usb_host_get_interface(keyboard, &function), ERROR_NONE);
    CHECK_EQ(function.interface_number, 2);
    CHECK_EQ(function.interface_count, 1);

    CHECK_EQ(usb_host_get_interface(&usb.device, &function), ERROR_INVALID_ARGUMENT);

    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    CHECK_EQ(cdcLog.stopCount, 1);
    CHECK_EQ(keyboardLog.stopCount, 1);
    CHECK_EQ(findChild("usbtest.0"), nullptr);
    CHECK_EQ(findChild("usbtest.2"), nullptr);
}

TEST_CASE("usb_host_device_add_start falls back to the less specific class drivers") {
    {
        DriverFixture drivers({ &hidDriver, &bootHidDriver });
        UsbDevice usb;
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        Device* keyboard = findChild("usbtest.2");
        REQUIRE_NE(keyboard, nullptr);
        CHECK_EQ(device_get_driver(keyboard), &bootHidDriver);
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
    {
        DriverFixture drivers({ &hidDriver });
        UsbDevice usb;
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        Device* keyboard = findChild("usbtest.2");
        REQUIRE_NE(keyboard, nullptr);
        CHECK_EQ(device_get_driver(keyboard), &hidDriver);
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
}

TEST_CASE("usb_host_device_add_start adds a device without children when no driver supports it") {
    DriverFixture drivers({ &wrongTypeDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK(device_is_ready(&usb.device));
    for (const char* name : { "usbtest.0", "usbtest.1", "usbtest.2", "usbtest.3" }) {
        CHECK_EQ(findChild(name), nullptr);
    }
    // Nobody listens
    const uint8_t data[] = { 1 };
    usb_host_device_receive(&usb.device, EP_KEYBOARD_IN, data, sizeof(data));
    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host_device_add_start skips a function whose driver fails to start") {
    DriverFixture drivers({ &cdcDriver, &keyboardDriver });
    cdcStartFails = true;
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK_EQ(findChild("usbtest.0"), nullptr);
    CHECK_EQ(findChild("usbtest.1"), nullptr);
    CHECK_NE(findChild("usbtest.2"), nullptr);
    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host_device_add_start gives the interfaces of an association whose driver fails to start their own drivers") {
    DriverFixture drivers({ &cdcDriver, &cdcDataDriver });
    cdcStartFails = true;
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK_EQ(findChild("usbtest.0"), nullptr);
    Device* data = findChild("usbtest.1");
    REQUIRE_NE(data, nullptr);
    UsbHostInterface function;
    REQUIRE_EQ(usb_host_get_interface(data, &function), ERROR_NONE);
    CHECK_EQ(function.interface_count, 1);

    // The association stays split when its driver works later
    cdcStartFails = false;
    CHECK_FALSE(usb_host_device_rescan(&usb.device));
    CHECK_NE(findChild("usbtest.0"), nullptr);
    CHECK_EQ(findChild("usbtest.1"), data);
    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("a function that fails to start keeps its device while a reference to it is held") {
    DriverFixture drivers({ &cdcDriver, &keyboardDriver });
    cdcStartFails = true;
    holdFailedDevice = true;
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    Device* held = heldDevice;
    REQUIRE_NE(held, nullptr);
    CHECK_EQ(findChild("usbtest.0"), nullptr);
    CHECK_FALSE(device_is_added(held));

    CHECK_NE(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    device_put(held);
    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("a USB device that fails to start is removed with usb_host_device_stop_remove") {
    DriverFixture drivers({ &productDriver });
    productStartFails = true;
    UsbDevice usb(0x1a86, 0x7523, COMPOSITE_CONFIGURATION, sizeof(COMPOSITE_CONFIGURATION));

    SUBCASE("without a reference") {
        CHECK_NE(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        CHECK_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }

    SUBCASE("with a reference") {
        holdFailedDevice = true;
        CHECK_NE(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        REQUIRE_EQ(heldDevice, &usb.device);
        CHECK_EQ(usb_host_device_stop_remove(&usb.device), ERROR_RESOURCE_BUSY);
        device_put(&usb.device);
        CHECK_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }

    // The memory of the device can be used again
    productStartFails = false;
    holdFailedDevice = false;
    usb.device = Device {};
    usb.device.name = "usbtest";
    usb.device.config = &usb.config;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK_EQ(productLog.startCount, 1);
    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host_device_add_start binds the functions in front of a malformed descriptor") {
    DriverFixture drivers({ &cdcDriver, &keyboardDriver });
    // Cut in the middle of the endpoint of the keyboard, then in front of the keyboard interface, then empty
    {
        UsbDevice usb(0x1234, 0x5678, COMPOSITE_CONFIGURATION, 82);
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        CHECK_NE(findChild("usbtest.0"), nullptr);
        CHECK_NE(findChild("usbtest.2"), nullptr);
        const uint8_t data[] = { 1 };
        usb_host_device_receive(&usb.device, EP_KEYBOARD_IN, data, sizeof(data));
        CHECK(keyboardLog.data.empty());
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
    {
        UsbDevice usb(0x1234, 0x5678, COMPOSITE_CONFIGURATION, 60);
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        CHECK_NE(findChild("usbtest.0"), nullptr);
        CHECK_EQ(findChild("usbtest.2"), nullptr);
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
    {
        UsbDevice usb(0x1234, 0x5678, nullptr, 0);
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        CHECK_EQ(findChild("usbtest.0"), nullptr);
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
}

TEST_CASE("usb_host_device_receive passes data to the driver of the interface with the endpoint") {
    DriverFixture drivers({ &cdcDriver, &keyboardDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    Device* cdc = findChild("usbtest.0");
    Device* keyboard = findChild("usbtest.2");
    REQUIRE_NE(cdc, nullptr);
    REQUIRE_NE(keyboard, nullptr);

    // An endpoint of the second interface of the association
    const uint8_t serial[] = { 'h', 'i' };
    usb_host_device_receive(&usb.device, EP_CDC_IN, serial, sizeof(serial));
    CHECK_EQ(cdcLog.device, cdc);
    CHECK_EQ(cdcLog.endpoint, EP_CDC_IN);
    CHECK_EQ(cdcLog.data, std::vector<uint8_t>({ 'h', 'i' }));
    CHECK(keyboardLog.data.empty());

    const uint8_t report[] = { 0, 0, 4, 0, 0, 0, 0, 0 };
    usb_host_device_receive(&usb.device, EP_KEYBOARD_IN, report, sizeof(report));
    CHECK_EQ(keyboardLog.device, keyboard);
    CHECK_EQ(keyboardLog.endpoint, EP_KEYBOARD_IN);
    CHECK_EQ(keyboardLog.data.size(), 8);

    // An interface without a driver, and an endpoint that doesn't exist
    cdcLog.data.clear();
    keyboardLog.data.clear();
    usb_host_device_receive(&usb.device, EP_VENDOR_IN, report, sizeof(report));
    usb_host_device_receive(&usb.device, 0x8F, report, sizeof(report));
    CHECK(cdcLog.data.empty());
    CHECK(keyboardLog.data.empty());

    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host_find_interface and usb_host_find_endpoint read the configuration descriptor") {
    DriverFixture drivers({ &cdcDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    Device* cdc = findChild("usbtest.0");
    REQUIRE_NE(cdc, nullptr);

    size_t length = 0;
    CHECK_EQ(usb_host_get_configuration_descriptor(cdc, &length), COMPOSITE_CONFIGURATION);
    CHECK_EQ(length, sizeof(COMPOSITE_CONFIGURATION));

    // Through the interface device and through the USB device
    UsbInterfaceInfo communication {};
    REQUIRE_EQ(usb_host_find_interface(cdc, 0, 0, &communication), ERROR_NONE);
    CHECK_EQ(communication.number, 0);
    CHECK_EQ(communication.endpoint_count, 1);
    CHECK_EQ(communication.interface_class, USB_CLASS_CODE_CDC);
    CHECK_EQ(communication.interface_subclass, 0x02);
    CHECK_EQ(communication.interface_protocol, 0x01);
    CHECK_EQ(communication.string_index, 4);
    // The class specific descriptor follows the interface descriptor
    const uint8_t* functional = usb_descriptor_next(COMPOSITE_CONFIGURATION, sizeof(COMPOSITE_CONFIGURATION), communication.descriptor);
    REQUIRE_NE(functional, nullptr);
    CHECK_EQ(functional[1], 0x24);

    UsbEndpointInfo endpoint {};
    REQUIRE_EQ(usb_host_find_endpoint(cdc, &communication, USB_TRANSFER_INTERRUPT, true, &endpoint), ERROR_NONE);
    CHECK_EQ(endpoint.address, EP_CDC_NOTIFY);
    CHECK_EQ(endpoint.type, USB_TRANSFER_INTERRUPT);
    CHECK_EQ(endpoint.max_packet_size, 8);
    CHECK_EQ(endpoint.interval, 16);
    // The bulk endpoints belong to the next interface
    CHECK_EQ(usb_host_find_endpoint(cdc, &communication, USB_TRANSFER_BULK, true, &endpoint), ERROR_NOT_FOUND);
    CHECK_EQ(usb_host_find_endpoint(cdc, &communication, USB_TRANSFER_INTERRUPT, false, &endpoint), ERROR_NOT_FOUND);

    UsbInterfaceInfo data {};
    REQUIRE_EQ(usb_host_find_interface(&usb.device, 1, 0, &data), ERROR_NONE);
    CHECK_EQ(data.interface_class, USB_CLASS_CODE_CDC_DATA);
    REQUIRE_EQ(usb_host_find_endpoint(&usb.device, &data, USB_TRANSFER_BULK, true, &endpoint), ERROR_NONE);
    CHECK_EQ(endpoint.address, EP_CDC_IN);
    CHECK_EQ(endpoint.max_packet_size, 64);
    REQUIRE_EQ(usb_host_find_endpoint(&usb.device, &data, USB_TRANSFER_BULK, false, &endpoint), ERROR_NONE);
    CHECK_EQ(endpoint.address, EP_CDC_OUT);

    // Alternate settings have their own endpoints, and the extra transactions aren't part of the packet size
    UsbInterfaceInfo vendor {};
    REQUIRE_EQ(usb_host_find_interface(cdc, 3, 1, &vendor), ERROR_NONE);
    CHECK_EQ(vendor.alt_setting, 1);
    REQUIRE_EQ(usb_host_find_endpoint(cdc, &vendor, USB_TRANSFER_INTERRUPT, true, &endpoint), ERROR_NONE);
    CHECK_EQ(endpoint.address, EP_VENDOR_IN);
    CHECK_EQ(endpoint.max_packet_size, 1024);
    CHECK_EQ(usb_host_find_endpoint(cdc, &vendor, USB_TRANSFER_BULK, false, &endpoint), ERROR_NOT_FOUND);
    REQUIRE_EQ(usb_host_find_interface(cdc, 3, 0, &vendor), ERROR_NONE);
    REQUIRE_EQ(usb_host_find_endpoint(cdc, &vendor, USB_TRANSFER_BULK, false, &endpoint), ERROR_NONE);
    CHECK_EQ(endpoint.address, EP_VENDOR_OUT);
    CHECK_EQ(usb_host_find_endpoint(cdc, &vendor, USB_TRANSFER_INTERRUPT, true, &endpoint), ERROR_NOT_FOUND);

    CHECK_EQ(usb_host_find_interface(cdc, 3, 2, &vendor), ERROR_NOT_FOUND);
    CHECK_EQ(usb_host_find_interface(cdc, 4, 0, &vendor), ERROR_NOT_FOUND);

    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host driver functions of an interface device go through the transport of the USB device") {
    DriverFixture drivers({ &cdcDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    Device* cdc = findChild("usbtest.0");
    REQUIRE_NE(cdc, nullptr);

    UsbHostDeviceInfo info {};
    REQUIRE_EQ(usb_host_get_info(cdc, &info), ERROR_NONE);
    CHECK_EQ(info.vendor_id, 0x1234);
    CHECK_EQ(info.product_id, 0x5678);
    CHECK_EQ(info.version, 0x0264);
    CHECK_EQ(info.speed, USB_HOST_SPEED_FULL);

    // SET_LINE_CODING of CDC ACM
    uint8_t line_coding[] = { 0x00, 0xC2, 0x01, 0x00, 0, 0, 8 };
    const UsbSetupPacket setup = { .request_type = 0x21, .request = 0x20, .value = 0, .index = 0, .length = sizeof(line_coding) };
    size_t length = 99;
    REQUIRE_EQ(usb_host_control_transfer(cdc, &setup, line_coding, &length, 0), ERROR_NONE);
    CHECK_EQ(usb.transport.setup.request, 0x20);
    CHECK_EQ(usb.transport.setup.length, sizeof(line_coding));
    CHECK_EQ(length, 0);

    REQUIRE_EQ(usb_host_claim_interface(cdc, 1, 0), ERROR_NONE);
    CHECK_EQ(usb.transport.claimedInterface, 1);
    CHECK_EQ(usb.transport.claimedAltSetting, 0);

    uint8_t text[] = { 'A', 'T' };
    REQUIRE_EQ(usb_host_transfer(cdc, EP_CDC_OUT, text, sizeof(text), &length, 0), ERROR_NONE);
    CHECK_EQ(usb.transport.transferEndpoint, EP_CDC_OUT);
    CHECK_EQ(usb.transport.transferred, std::vector<uint8_t>({ 'A', 'T' }));
    CHECK_EQ(length, 2);

    REQUIRE_EQ(usb_host_endpoint_listen(cdc, EP_CDC_IN, true), ERROR_NONE);
    CHECK_EQ(usb.transport.listenEndpoint, EP_CDC_IN);
    CHECK(usb.transport.listening);
    REQUIRE_EQ(usb_host_endpoint_listen(cdc, EP_CDC_IN, false), ERROR_NONE);
    CHECK_FALSE(usb.transport.listening);

    REQUIRE_EQ(usb_host_clear_halt(cdc, EP_CDC_IN), ERROR_NONE);
    CHECK_EQ(usb.transport.clearedEndpoint, EP_CDC_IN);

    REQUIRE_EQ(usb_host_release_interface(cdc, 1), ERROR_NONE);
    CHECK_EQ(usb.transport.releasedInterface, 1);

    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host_get_string converts a string descriptor to UTF-8") {
    DriverFixture drivers({ &hidDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);

    // "Aé€😀": 1, 2, 3 and 4 bytes in UTF-8, the last one as a surrogate pair
    usb.transport.controlResponse = { 12, USB_DESCRIPTOR_TYPE_STRING, 'A', 0x00, 0xE9, 0x00, 0xAC, 0x20, 0x3D, 0xD8, 0x00, 0xDE };
    char text[32];
    REQUIRE_EQ(usb_host_get_string(&usb.device, 2, text, sizeof(text), 0), ERROR_NONE);
    CHECK_EQ(std::string(text), "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
    CHECK_EQ(usb.transport.setup.request_type, USB_DIRECTION_IN);
    CHECK_EQ(usb.transport.setup.request, 0x06);
    CHECK_EQ(usb.transport.setup.value, 0x0302);
    CHECK_EQ(usb.transport.setup.index, 0x0409);

    // A character that doesn't fit completely is left out
    char small[6];
    REQUIRE_EQ(usb_host_get_string(&usb.device, 2, small, sizeof(small), 0), ERROR_NONE);
    CHECK_EQ(std::string(small), "A\xC3\xA9");
    char tiny[1] = { 'x' };
    REQUIRE_EQ(usb_host_get_string(&usb.device, 2, tiny, sizeof(tiny), 0), ERROR_NONE);
    CHECK_EQ(tiny[0], '\0');

    // The length of the descriptor counts, not the length of the transfer
    usb.transport.controlResponse = { 4, USB_DESCRIPTOR_TYPE_STRING, 'B', 0x00, 'C', 0x00 };
    REQUIRE_EQ(usb_host_get_string(&usb.device, 2, text, sizeof(text), 0), ERROR_NONE);
    CHECK_EQ(std::string(text), "B");

    text[0] = 'x';
    CHECK_EQ(usb_host_get_string(&usb.device, 0, text, sizeof(text), 0), ERROR_NOT_FOUND);
    CHECK_EQ(text[0], '\0');
    usb.transport.controlResponse = { 4, USB_DESCRIPTOR_TYPE_DEVICE, 'B', 0x00 };
    CHECK_EQ(usb_host_get_string(&usb.device, 2, text, sizeof(text), 0), ERROR_RESOURCE);
    usb.transport.controlResponse = {};
    CHECK_EQ(usb_host_get_string(&usb.device, 2, text, sizeof(text), 0), ERROR_RESOURCE);

    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
}

TEST_CASE("usb_host_device_stop_remove can be repeated while a reference to a child is held") {
    DriverFixture drivers({ &cdcDriver, &keyboardDriver });
    UsbDevice usb;
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);

    Device* cdc = nullptr;
    REQUIRE_EQ(device_get_by_name("usbtest.0", &cdc), ERROR_NONE);
    CHECK_NE(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    CHECK_EQ(cdcLog.stopCount, 1);
    // No data reaches a child that is stopped
    const uint8_t data[] = { 1 };
    usb_host_device_receive(&usb.device, EP_CDC_IN, data, sizeof(data));
    CHECK(cdcLog.data.empty());

    device_put(cdc);
    REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    CHECK_EQ(cdcLog.stopCount, 1);
    CHECK_EQ(keyboardLog.stopCount, 1);
}

TEST_CASE("usb_host_device_is_interface_bound tells which interfaces have a driver") {
    DriverFixture drivers({ &productDriver, &cdcDriver });
    {
        UsbDevice usb;
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        CHECK(usb_host_device_is_interface_bound(&usb.device, 0));
        CHECK(usb_host_device_is_interface_bound(&usb.device, 1));
        CHECK_FALSE(usb_host_device_is_interface_bound(&usb.device, 2));
        CHECK_FALSE(usb_host_device_is_interface_bound(&usb.device, 3));
        CHECK_FALSE(usb_host_device_is_interface_bound(&usb.device, 31));
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
    {
        // The driver of a product has every interface
        UsbDevice usb(0x1a86, 0x7523, COMPOSITE_CONFIGURATION, sizeof(COMPOSITE_CONFIGURATION));
        REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
        CHECK(usb_host_device_is_interface_bound(&usb.device, 2));
        CHECK(usb_host_device_is_interface_bound(&usb.device, 3));
        REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
    }
}

TEST_CASE("usb_host_device_rescan binds the drivers that were added later") {
    DriverFixture drivers({ &cdcDriver });
    UsbDevice usb(0x1a86, 0x7523, COMPOSITE_CONFIGURATION, sizeof(COMPOSITE_CONFIGURATION));
    REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
    CHECK_EQ(findChild("usbtest.2"), nullptr);

    // Nothing changed
    CHECK_FALSE(usb_host_device_rescan(&usb.device));
    CHECK_EQ(cdcLog.startCount, 1);

    {
        DriverFixture later({ &keyboardDriver });
        cdcLog.startCount = 1;
        CHECK_FALSE(usb_host_device_rescan(&usb.device));
        Device* keyboard = findChild("usbtest.2");
        REQUIRE_NE(keyboard, nullptr);
        CHECK_EQ(device_get_driver(keyboard), &keyboardDriver);
        CHECK(usb_host_device_is_interface_bound(&usb.device, 2));
        // The function that had a driver keeps it
        CHECK_EQ(cdcLog.startCount, 1);
        CHECK_EQ(cdcLog.stopCount, 0);

        const uint8_t report[] = { 0, 0, 4, 0, 0, 0, 0, 0 };
        usb_host_device_receive(&usb.device, EP_KEYBOARD_IN, report, sizeof(report));
        CHECK_EQ(keyboardLog.device, keyboard);

        // A driver for the product needs the device to be added again
        {
            DriverFixture product({ &productDriver });
            CHECK(usb_host_device_rescan(&usb.device));
            CHECK_EQ(device_get_driver(&usb.device)->device_type, &USB_HOST_DEVICE_TYPE);
            CHECK_NE(device_get_driver(&usb.device), &productDriver);
            REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
            usb.device = Device {};
            usb.device.name = "usbtest";
            usb.device.config = &usb.config;
            REQUIRE_EQ(usb_host_device_add_start(&usb.device, nullptr), ERROR_NONE);
            CHECK_EQ(device_get_driver(&usb.device), &productDriver);
            // It has nothing to bind later
            CHECK_FALSE(usb_host_device_rescan(&usb.device));
            REQUIRE_EQ(usb_host_device_stop_remove(&usb.device), ERROR_NONE);
        }
    }
}
