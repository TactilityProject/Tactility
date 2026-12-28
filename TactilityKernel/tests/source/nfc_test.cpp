#include "doctest.h"

#include <cstring>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/nfc.h>

namespace {

bool field_enabled = false;

error_t get_technologies(Device*, uint32_t* technologies) {
    *technologies = NFC_TECHNOLOGY_ISO14443A;
    return ERROR_NONE;
}

error_t set_field_enabled(Device*, bool enabled) {
    field_enabled = enabled;
    return ERROR_NONE;
}

error_t detect(Device*, uint32_t technologies, NfcTag* tag) {
    if ((technologies & NFC_TECHNOLOGY_ISO14443A) == 0) return ERROR_NOT_FOUND;
    *tag = {.technology = NFC_TECHNOLOGY_ISO14443A, .uid = {1, 2, 3, 4}, .uid_length = 4, .atqa = {4, 0}, .sak = 8};
    return ERROR_NONE;
}

error_t transceive(Device*, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t) {
    if (tx_length > rx_capacity) return ERROR_BUFFER_OVERFLOW;
    memcpy(rx_data, tx_data, tx_length);
    *rx_length = tx_length;
    return ERROR_NONE;
}

error_t type2_write_page(Device*, uint8_t page, const uint8_t[4]) {
    return page < 4 ? ERROR_NOT_ALLOWED : ERROR_NONE;
}

const NfcApi api = {
    .get_technologies = get_technologies,
    .set_field_enabled = set_field_enabled,
    .detect = detect,
    .transceive = transceive,
    .type2_write_page = type2_write_page,
    .mifare_authenticate = nullptr,
};

Driver driver = {
    .name = "nfc_test",
    .compatible = (const char*[]) {"nfc_test", nullptr},
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = &api,
    .device_type = &NFC_TYPE,
    .internal = nullptr
};

} // namespace

TEST_CASE("the nfc functions call the driver") {
    Device device = {.name = "nfc_test_device", .config = nullptr, .parent = nullptr};
    REQUIRE_EQ(driver_construct_add(&driver), ERROR_NONE);
    REQUIRE_EQ(device_construct_add(&device, "nfc_test"), ERROR_NONE);
    REQUIRE_EQ(device_start(&device), ERROR_NONE);

    uint32_t technologies = 0;
    CHECK_EQ(nfc_get_technologies(&device, &technologies), ERROR_NONE);
    CHECK_EQ(technologies, NFC_TECHNOLOGY_ISO14443A);

    CHECK_EQ(nfc_set_field_enabled(&device, true), ERROR_NONE);
    CHECK(field_enabled);

    NfcTag tag;
    CHECK_EQ(nfc_detect(&device, NFC_TECHNOLOGY_FELICA, &tag), ERROR_NOT_FOUND);
    CHECK_EQ(nfc_detect(&device, NFC_TECHNOLOGY_ISO14443A, &tag), ERROR_NONE);
    CHECK_EQ(tag.uid_length, 4);

    const uint8_t request[] = {0x30, 0x04};
    uint8_t response[2] = {};
    size_t length = 0;
    CHECK_EQ(nfc_transceive(&device, request, sizeof(request), response, 1, &length, 10), ERROR_BUFFER_OVERFLOW);
    CHECK_EQ(nfc_transceive(&device, request, sizeof(request), response, sizeof(response), &length, 10), ERROR_NONE);
    CHECK_EQ(length, 2);
    CHECK_EQ(memcmp(request, response, 2), 0);

    const uint8_t page[4] = {};
    CHECK_EQ(nfc_type2_write_page(&device, 3, page), ERROR_NOT_ALLOWED);
    CHECK_EQ(nfc_type2_write_page(&device, 4, page), ERROR_NONE);

    // Optional for drivers
    const uint8_t key[NFC_MIFARE_KEY_LENGTH] = {};
    CHECK_EQ(nfc_mifare_authenticate(&device, 0, NFC_MIFARE_KEY_A, key), ERROR_NOT_SUPPORTED);

    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&driver), ERROR_NONE);
}
