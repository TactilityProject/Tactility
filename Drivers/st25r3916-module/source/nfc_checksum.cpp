// SPDX-License-Identifier: Apache-2.0
#include <drivers/nfc_checksum.h>

static uint16_t crc_reflected(uint16_t crc, const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1) != 0 ? (crc >> 1) ^ 0x8408 : crc >> 1;
        }
    }
    return crc;
}

uint16_t nfc_crc_iso14443a(const uint8_t* data, size_t length) {
    return crc_reflected(0x6363, data, length);
}

uint16_t nfc_crc_iso15693(const uint8_t* data, size_t length) {
    return static_cast<uint16_t>(~crc_reflected(0xFFFF, data, length));
}

uint16_t nfc_crc_felica(const uint8_t* data, size_t length) {
    uint16_t crc = 0;
    for (size_t i = 0; i < length; i++) {
        crc ^= static_cast<uint16_t>(data[i] << 8);
        for (int bit = 0; bit < 8; bit++) {
            crc = static_cast<uint16_t>((crc & 0x8000) != 0 ? (crc << 1) ^ 0x1021 : crc << 1);
        }
    }
    return crc;
}
