#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/hid.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr uint16_t REPORT_MAP_HANDLE = 20;
constexpr uint16_t INPUT_REPORT_HANDLE = 22;
constexpr uint16_t INPUT_REFERENCE_HANDLE = 24;
constexpr uint16_t OUTPUT_REPORT_HANDLE = 26;
constexpr uint16_t OUTPUT_REFERENCE_HANDLE = 28;
constexpr uint16_t PNP_ID_HANDLE = 32;

const uint8_t REPORT_MAP[] = { 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0 };

// region Fake transport

struct FakeGatt {
    std::map<uint16_t, std::vector<uint8_t>> values;
    std::vector<uint16_t> subscribed;
    uint16_t writtenHandle = 0;
    std::vector<uint8_t> written;
    bool writtenWithResponse = true;
    TickType_t writeTimeout = 1;
    bool notifyFails = false;
};

error_t fakeRead(void* context, uint16_t handle, uint8_t* data, size_t capacity, size_t* out_length, TickType_t) {
    auto* gatt = static_cast<FakeGatt*>(context);
    auto entry = gatt->values.find(handle);
    if (entry == gatt->values.end()) {
        return ERROR_NOT_FOUND;
    }
    *out_length = entry->second.size();
    memcpy(data, entry->second.data(), std::min(capacity, entry->second.size()));
    return ERROR_NONE;
}

error_t fakeWrite(void* context, uint16_t handle, const uint8_t* data, size_t length, bool with_response, TickType_t timeout) {
    auto* gatt = static_cast<FakeGatt*>(context);
    gatt->writtenHandle = handle;
    gatt->written.assign(data, data + length);
    gatt->writtenWithResponse = with_response;
    gatt->writeTimeout = timeout;
    return ERROR_NONE;
}

error_t fakeSetNotify(void* context, uint16_t handle, bool enabled, TickType_t) {
    auto* gatt = static_cast<FakeGatt*>(context);
    if (gatt->notifyFails) {
        return ERROR_TIMEOUT;
    }
    if (enabled) {
        gatt->subscribed.push_back(handle);
    } else {
        std::erase(gatt->subscribed, handle);
    }
    return ERROR_NONE;
}

uint16_t fakeGetMtu(void*) {
    return 23;
}

error_t fakeDisconnect(void*) {
    return ERROR_NONE;
}

bool fakeIsConnected(void*) {
    return true;
}

const BlePeerTransportApi FAKE_TRANSPORT_API = {
    .read = fakeRead,
    .write = fakeWrite,
    .set_notify = fakeSetNotify,
    .get_mtu = fakeGetMtu,
    .disconnect = fakeDisconnect,
    .is_connected = fakeIsConnected,
    .get_rssi = nullptr,
    .set_connection_params = nullptr,
    .set_phy = nullptr,
    .set_data_length = nullptr,
};

// endregion

// region HID driver of the vendor

struct VendorLog {
    uint8_t reportId = 0;
    std::vector<uint8_t> report;
    HidInfo info {};
    std::vector<uint8_t> descriptor;
    Device* device = nullptr;
};

VendorLog vendorLog;

error_t vendorStart(Device* device) {
    vendorLog.device = device;
    hid_get_info(device, &vendorLog.info);
    const uint8_t* descriptor = nullptr;
    size_t length = 0;
    if (hid_get_report_descriptor(device, &descriptor, &length) == ERROR_NONE) {
        vendorLog.descriptor.assign(descriptor, descriptor + length);
    }
    return ERROR_NONE;
}

void vendorOnInputReport(Device*, uint8_t report_id, const uint8_t* data, size_t length) {
    vendorLog.reportId = report_id;
    vendorLog.report.assign(data, data + length);
}

const HidDriverApi VENDOR_API = {
    .on_input_report = vendorOnInputReport,
};

Driver vendorDriver = {
    .name = "hog_test_vendor",
    .compatible = (const char*[]) { "hid,045e:02fd", nullptr },
    .start_device = vendorStart,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &VENDOR_API,
    .device_type = &HID_DEVICE_TYPE,
    .internal = nullptr,
};

// endregion

struct HidPeer {
    FakeGatt gatt;
    BleGattDescriptor inputDescriptors[1] {};
    BleGattDescriptor outputDescriptors[1] {};
    BleGattCharacteristic hidCharacteristics[3] {};
    BleGattCharacteristic disCharacteristics[1] {};
    BleGattService services[2] {};
    BlePeerConfig config {};
    Device* device = nullptr;

    /** Creates the peer device and adds and starts it */
    error_t addStart() {
        REQUIRE_EQ(device_create(nullptr, "hog_test_peer", &config, sizeof(config), &device), ERROR_NONE);
        const error_t error = ble_peer_add_start(device);
        if (error != ERROR_NONE) {
            device_destroy(device);
            device = nullptr;
        }
        return error;
    }

    error_t destroy() {
        const error_t error = device_destroy(device);
        if (error == ERROR_NONE) {
            device = nullptr;
        }
        return error;
    }

    HidPeer() {
        ble_uuid_from_16(0x2908, &inputDescriptors[0].uuid);
        inputDescriptors[0].handle = INPUT_REFERENCE_HANDLE;
        ble_uuid_from_16(0x2908, &outputDescriptors[0].uuid);
        outputDescriptors[0].handle = OUTPUT_REFERENCE_HANDLE;

        ble_uuid_from_16(0x2A4B, &hidCharacteristics[0].uuid);
        hidCharacteristics[0].handle = REPORT_MAP_HANDLE;
        hidCharacteristics[0].properties = BLE_GATT_PROPERTY_READ;
        ble_uuid_from_16(0x2A4D, &hidCharacteristics[1].uuid);
        hidCharacteristics[1].handle = INPUT_REPORT_HANDLE;
        hidCharacteristics[1].properties = BLE_GATT_PROPERTY_READ | BLE_GATT_PROPERTY_NOTIFY;
        hidCharacteristics[1].descriptors = inputDescriptors;
        hidCharacteristics[1].descriptor_count = 1;
        ble_uuid_from_16(0x2A4D, &hidCharacteristics[2].uuid);
        hidCharacteristics[2].handle = OUTPUT_REPORT_HANDLE;
        hidCharacteristics[2].properties = BLE_GATT_PROPERTY_READ | BLE_GATT_PROPERTY_WRITE | BLE_GATT_PROPERTY_WRITE_NO_RESPONSE;
        hidCharacteristics[2].descriptors = outputDescriptors;
        hidCharacteristics[2].descriptor_count = 1;
        ble_uuid_from_16(0x2A50, &disCharacteristics[0].uuid);
        disCharacteristics[0].handle = PNP_ID_HANDLE;
        disCharacteristics[0].properties = BLE_GATT_PROPERTY_READ;

        ble_uuid_from_16(0x180A, &services[0].uuid);
        services[0].characteristics = disCharacteristics;
        services[0].characteristic_count = 1;
        ble_uuid_from_16(0x1812, &services[1].uuid);
        services[1].characteristics = hidCharacteristics;
        services[1].characteristic_count = 3;

        gatt.values[REPORT_MAP_HANDLE].assign(REPORT_MAP, REPORT_MAP + sizeof(REPORT_MAP));
        gatt.values[INPUT_REFERENCE_HANDLE] = { 1, HID_REPORT_INPUT };
        gatt.values[OUTPUT_REFERENCE_HANDLE] = { 1, HID_REPORT_OUTPUT };
        gatt.values[PNP_ID_HANDLE] = { 0x02, 0x5E, 0x04, 0xFD, 0x02, 0x08, 0x01 };

        config.name = "Controller";
        config.services = services;
        config.service_count = 2;
        config.transport = &FAKE_TRANSPORT_API;
        config.transport_context = &gatt;
    }

    ~HidPeer() {
        if (device != nullptr) {
            device_destroy(device);
        }
    }
};

/** Removes the vendor driver when a test ends, also after a failed REQUIRE */
struct VendorDriverGuard {
    VendorDriverGuard() { REQUIRE_EQ(driver_construct_add(&vendorDriver), ERROR_NONE); }
    ~VendorDriverGuard() { driver_remove_destruct(&vendorDriver); }
};


} // namespace

TEST_CASE("hid_over_gatt adds a HID device with the report map and the ids of the peer") {
    vendorLog = {};
    VendorDriverGuard driverGuard;
    HidPeer peer;
    REQUIRE_EQ(peer.addStart(), ERROR_NONE);
    CHECK_EQ(std::string(device_get_driver(peer.device)->name), "hid_over_gatt");

    REQUIRE(vendorLog.device != nullptr);
    CHECK_EQ(std::string(vendorLog.device->name), "hog_test_peer_hid");
    CHECK_EQ(device_get_parent(vendorLog.device), peer.device);
    CHECK_EQ(vendorLog.info.bus, HID_BUS_BLUETOOTH);
    CHECK_EQ(vendorLog.info.vendor_id, 0x045E);
    CHECK_EQ(vendorLog.info.product_id, 0x02FD);
    CHECK_EQ(vendorLog.info.version, 0x0108);
    CHECK_EQ(vendorLog.descriptor, std::vector<uint8_t>(REPORT_MAP, REPORT_MAP + sizeof(REPORT_MAP)));
    CHECK_EQ(peer.gatt.subscribed, std::vector<uint16_t>({ INPUT_REPORT_HANDLE }));

    SUBCASE("input reports go to the HID driver with their id") {
        const uint8_t report[] = { 0x10, 0x20 };
        ble_peer_notify(peer.device, INPUT_REPORT_HANDLE, report, sizeof(report));
        CHECK_EQ(vendorLog.reportId, 1);
        CHECK_EQ(vendorLog.report, std::vector<uint8_t>({ 0x10, 0x20 }));
    }

    SUBCASE("output reports are written without waiting") {
        const uint8_t leds[] = { 0x02 };
        REQUIRE_EQ(hid_send_report(vendorLog.device, HID_REPORT_OUTPUT, 1, leds, sizeof(leds)), ERROR_NONE);
        CHECK_EQ(peer.gatt.writtenHandle, OUTPUT_REPORT_HANDLE);
        CHECK_EQ(peer.gatt.written, std::vector<uint8_t>({ 0x02 }));
        CHECK_FALSE(peer.gatt.writtenWithResponse);
        CHECK_EQ(peer.gatt.writeTimeout, 0);
        CHECK_EQ(hid_send_report(vendorLog.device, HID_REPORT_FEATURE, 1, leds, sizeof(leds)), ERROR_NOT_FOUND);
    }

    REQUIRE_EQ(peer.destroy(), ERROR_NONE);
    Device* hid = nullptr;
    CHECK_NE(device_get_by_name("hog_test_peer_hid", &hid), ERROR_NONE);
    // The link stays up, so the notifications are disabled
    CHECK(peer.gatt.subscribed.empty());
}

TEST_CASE("hid_over_gatt refuses a peer when no input report can be subscribed to") {
    vendorLog = {};
    VendorDriverGuard driverGuard;
    HidPeer peer;
    peer.gatt.notifyFails = true;
    CHECK_EQ(peer.addStart(), ERROR_RESOURCE);
    CHECK(vendorLog.device == nullptr);
    Device* hid = nullptr;
    CHECK_NE(device_get_by_name("hog_test_peer_hid", &hid), ERROR_NONE);
}
