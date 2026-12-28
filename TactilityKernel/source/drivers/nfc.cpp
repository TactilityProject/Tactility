// SPDX-License-Identifier: Apache-2.0
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/drivers/nfc.h>

#define NFC_DRIVER_API(device) ((const struct NfcApi*)device_get_driver(device)->api)

extern "C" {

error_t nfc_get_technologies(Device* device, uint32_t* technologies) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return NFC_DRIVER_API(device)->get_technologies(device, technologies);
}

error_t nfc_set_field_enabled(Device* device, bool enabled) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return NFC_DRIVER_API(device)->set_field_enabled(device, enabled);
}

error_t nfc_detect(Device* device, uint32_t technologies, NfcTag* tag) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return NFC_DRIVER_API(device)->detect(device, technologies, tag);
}

error_t nfc_transceive(Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return NFC_DRIVER_API(device)->transceive(device, tx_data, tx_length, rx_data, rx_capacity, rx_length, timeout_ms);
}

error_t nfc_type2_write_page(Device* device, uint8_t page, const uint8_t data[4]) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return NFC_DRIVER_API(device)->type2_write_page(device, page, data);
}

error_t nfc_mifare_authenticate(Device* device, uint8_t block, NfcMifareKeyType key_type, const uint8_t key[NFC_MIFARE_KEY_LENGTH]) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* api = NFC_DRIVER_API(device);
    if (api->mifare_authenticate == nullptr) return ERROR_NOT_SUPPORTED;
    return api->mifare_authenticate(device, block, key_type, key);
}

const DeviceType NFC_TYPE {
    .name = "nfc"
};
}
