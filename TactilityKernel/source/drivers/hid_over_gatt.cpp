// SPDX-License-Identifier: Apache-2.0

// HID over GATT: a peer with the HID service becomes a device on the HID bus

#include <tactility/drivers/ble_battery_internal.h>
#include <tactility/drivers/ble_peer.h>
#include <tactility/drivers/hid.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#define TAG "hid_over_gatt"

namespace {

constexpr uint16_t UUID_HID_SERVICE = 0x1812;
constexpr uint16_t UUID_DEVICE_INFORMATION_SERVICE = 0x180A;
constexpr uint16_t UUID_REPORT = 0x2A4D;
constexpr uint16_t UUID_REPORT_MAP = 0x2A4B;
constexpr uint16_t UUID_PNP_ID = 0x2A50;
constexpr uint16_t UUID_REPORT_REFERENCE = 0x2908;

constexpr size_t MAX_REPORTS = 16;
// The maximum length of a GATT attribute value
constexpr size_t MAX_REPORT_MAP_SIZE = 512;
constexpr size_t PNP_ID_SIZE = 7;
constexpr size_t NAME_SIZE = 32;
constexpr TickType_t GATT_TIMEOUT = pdMS_TO_TICKS(10000);

struct Report {
    uint16_t handle;
    uint8_t properties;
    uint8_t id;
    // From the Report Reference descriptor, 0 when it has none
    uint8_t type;
    bool subscribed;

    bool isInput() const {
        return type == HID_REPORT_INPUT || (type == 0 && (properties & BLE_GATT_PROPERTY_NOTIFY) != 0);
    }
};

struct HidOverGatt {
    Device* peer = nullptr;
    // Created by this driver, which holds a reference until it stops. Its release frees the context.
    Device* hid = nullptr;
    // Set when the driver stopped, so holders of the HID device can't write to the peer anymore
    std::atomic<bool> stopped { false };
    HidDeviceConfig config {};
    char name[NAME_SIZE] {};
    Report reports[MAX_REPORTS] {};
    size_t report_count = 0;
    uint8_t report_map[MAX_REPORT_MAP_SIZE] {};
    size_t report_map_length = 0;
    // The power supply of the Battery service, when the peer has it
    BleBattery* battery = nullptr;
};

HidOverGatt* get_context(Device* device) {
    return static_cast<HidOverGatt*>(device_get_driver_data(device));
}

void release_context(void* context) {
    tt::deleteObject(static_cast<HidOverGatt*>(context));
}

const BleGattCharacteristic* find_characteristic(Device* peer, uint16_t service_uuid, uint16_t characteristic_uuid) {
    BleUuid uuid;
    ble_uuid_from_16(service_uuid, &uuid);
    const BleGattService* service = ble_peer_find_service(peer, &uuid);
    if (service == nullptr) {
        return nullptr;
    }
    ble_uuid_from_16(characteristic_uuid, &uuid);
    return ble_gatt_service_find_characteristic(service, &uuid);
}

/** Reads the vendor and product id from the Device Information service, when the peer has it */
void read_pnp_id(Device* peer, HidInfo& info) {
    const BleGattCharacteristic* pnp_id = find_characteristic(peer, UUID_DEVICE_INFORMATION_SERVICE, UUID_PNP_ID);
    if (pnp_id == nullptr) {
        return;
    }
    uint8_t value[PNP_ID_SIZE];
    size_t length = 0;
    if (ble_peer_read(peer, pnp_id->handle, value, sizeof(value), &length, GATT_TIMEOUT) != ERROR_NONE || length < PNP_ID_SIZE) {
        LOG_W(TAG, "Failed to read the PnP ID");
        return;
    }
    // Vendor id source, then vendor id, product id and version, little endian
    info.vendor_id = static_cast<uint16_t>(value[1] | (value[2] << 8));
    info.product_id = static_cast<uint16_t>(value[3] | (value[4] << 8));
    info.version = static_cast<uint16_t>(value[5] | (value[6] << 8));
}

void read_reports(HidOverGatt& context, const BleGattService& service) {
    BleUuid report_uuid;
    ble_uuid_from_16(UUID_REPORT, &report_uuid);
    BleUuid reference_uuid;
    ble_uuid_from_16(UUID_REPORT_REFERENCE, &reference_uuid);
    for (size_t i = 0; i < service.characteristic_count && context.report_count < MAX_REPORTS; i++) {
        const BleGattCharacteristic& characteristic = service.characteristics[i];
        if (!ble_uuid_equals(&characteristic.uuid, &report_uuid)) {
            continue;
        }
        Report& report = context.reports[context.report_count++];
        report = { characteristic.handle, characteristic.properties, 0, 0, false };
        const BleGattDescriptor* reference = ble_gatt_characteristic_find_descriptor(&characteristic, &reference_uuid);
        if (reference == nullptr) {
            continue;
        }
        uint8_t value[2];
        size_t length = 0;
        if (ble_peer_read(context.peer, reference->handle, value, sizeof(value), &length, GATT_TIMEOUT) == ERROR_NONE && length >= 2) {
            report.id = value[0];
            report.type = value[1];
        } else {
            LOG_W(TAG, "Failed to read the report reference of %u", characteristic.handle);
        }
    }
}

/** @return false when the peer has input reports and none of them could be subscribed to */
bool subscribe_input_reports(HidOverGatt& context) {
    size_t input_count = 0;
    size_t subscribed_count = 0;
    for (size_t i = 0; i < context.report_count; i++) {
        Report& report = context.reports[i];
        if (!report.isInput() || (report.properties & BLE_GATT_PROPERTY_NOTIFY) == 0) {
            continue;
        }
        input_count++;
        if (ble_peer_set_notify(context.peer, report.handle, true, GATT_TIMEOUT) == ERROR_NONE) {
            report.subscribed = true;
            subscribed_count++;
        } else {
            LOG_W(TAG, "Failed to subscribe to report %u", report.id);
        }
    }
    return input_count == 0 || subscribed_count > 0;
}

/** Disables the notifications of a peer that stays connected */
void unsubscribe_input_reports(HidOverGatt& context) {
    if (!ble_peer_is_connected(context.peer)) {
        return;
    }
    for (size_t i = 0; i < context.report_count; i++) {
        Report& report = context.reports[i];
        if (report.subscribed && ble_peer_set_notify(context.peer, report.handle, false, GATT_TIMEOUT) == ERROR_NONE) {
            report.subscribed = false;
        }
    }
}

error_t send_report(void* transport_context, HidReportType type, uint8_t report_id, const uint8_t* data, size_t length) {
    auto* context = static_cast<HidOverGatt*>(transport_context);
    if (context->stopped) {
        return ERROR_INVALID_STATE;
    }
    for (size_t i = 0; i < context->report_count; i++) {
        const Report& report = context->reports[i];
        if (report.type != type || report.id != report_id) {
            continue;
        }
        // HID drivers send reports from their input report handler, so this must not wait
        const bool with_response = (report.properties & BLE_GATT_PROPERTY_WRITE_NO_RESPONSE) == 0;
        return ble_peer_write(context->peer, report.handle, data, length, with_response, 0);
    }
    return ERROR_NOT_FOUND;
}

const HidTransportApi HID_TRANSPORT_API = {
    .send_report = send_report,
};

} // namespace

extern "C" {

static void on_notify(Device* device, uint16_t handle, const uint8_t* data, size_t length) {
    auto* context = get_context(device);
    if (context->battery != nullptr && ble_battery_on_notify(context->battery, handle, data, length)) {
        return;
    }
    for (size_t i = 0; i < context->report_count; i++) {
        if (context->reports[i].handle == handle) {
            hid_report_input(context->hid, context->reports[i].id, data, length);
            return;
        }
    }
}

static error_t start_device(Device* device) {
    BleUuid uuid;
    ble_uuid_from_16(UUID_HID_SERVICE, &uuid);
    const BleGattService* service = ble_peer_find_service(device, &uuid);
    if (service == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }

    auto* context = tt::newObject<HidOverGatt>();
    if (context == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    context->peer = device;

    read_reports(*context, *service);
    const BleGattCharacteristic* report_map = find_characteristic(device, UUID_HID_SERVICE, UUID_REPORT_MAP);
    if (report_map == nullptr ||
        ble_peer_read(device, report_map->handle, context->report_map, sizeof(context->report_map), &context->report_map_length, GATT_TIMEOUT) != ERROR_NONE) {
        LOG_W(TAG, "Failed to read the report map");
        context->report_map_length = 0;
    }
    context->report_map_length = std::min(context->report_map_length, sizeof(context->report_map));

    context->config.info = { HID_BUS_BLUETOOTH, 0, 0, 0 };
    read_pnp_id(device, context->config.info);
    if (!subscribe_input_reports(*context)) {
        tt::deleteObject(context);
        return ERROR_RESOURCE;
    }

    snprintf(context->name, sizeof(context->name), "%s_hid", device->name);
    context->config.report_descriptor = context->report_map_length > 0 ? context->report_map : nullptr;
    context->config.report_descriptor_length = context->report_map_length;
    context->config.transport = &HID_TRANSPORT_API;
    context->config.transport_context = context;
    error_t error = device_create(device, context->name, &context->config, sizeof(context->config), &context->hid);
    if (error != ERROR_NONE) {
        unsubscribe_input_reports(*context);
        tt::deleteObject(context);
        return error;
    }
    device_set_release(context->hid, release_context, context);

    device_set_driver_data(device, context);
    error = hid_device_add_start(context->hid);
    if (error != ERROR_NONE) {
        device_set_driver_data(device, nullptr);
        unsubscribe_input_reports(*context);
        context->stopped = true;
        device_destroy(context->hid);
        return error;
    }
    // The HID device works without it
    const error_t battery_error = ble_battery_add_start(device, &context->battery);
    if (battery_error != ERROR_NONE && battery_error != ERROR_NOT_SUPPORTED) {
        LOG_W(TAG, "Failed to add the battery of %s: %s", device->name, error_to_string(battery_error));
    }
    return ERROR_NONE;
}

static error_t stop_device(Device* device) {
    auto* context = get_context(device);
    const error_t hid_error = device_stop_remove(context->hid);
    if (hid_error != ERROR_NONE) {
        return hid_error;
    }
    if (context->battery != nullptr) {
        const error_t error = ble_battery_stop_remove(context->battery);
        if (error != ERROR_NONE) {
            return error;
        }
        context->battery = nullptr;
    }
    unsubscribe_input_reports(*context);
    device_set_driver_data(device, nullptr);
    context->stopped = true;
    device_put(context->hid);
    return ERROR_NONE;
}

static const BlePeerDriverApi HID_OVER_GATT_API = {
    .on_notify = on_notify,
};

Driver hid_over_gatt_driver = {
    .name = "hid_over_gatt",
    .compatible = (const char*[]) { BLE_PEER_COMPATIBLE_SERVICE_PREFIX "1812", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &HID_OVER_GATT_API,
    .device_type = &BLE_PEER_TYPE,
    .internal = nullptr,
};

} // extern "C"
