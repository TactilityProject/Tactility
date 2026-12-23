// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <drivers/iso15693_coding.h>
#include <drivers/nfc_checksum.h>

#include <cstring>

TEST_CASE("the checksums match known values") {
    const uint8_t check_data[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK_EQ(nfc_crc_iso14443a(check_data, sizeof(check_data)), 0xBF05);
    CHECK_EQ(nfc_crc_iso15693(check_data, sizeof(check_data)), 0x906E);
    CHECK_EQ(nfc_crc_felica(check_data, sizeof(check_data)), 0x31C3);

    // The HLTA frame is always sent as 50 00 57 CD
    const uint8_t halt[] = {0x50, 0x00};
    CHECK_EQ(nfc_crc_iso14443a(halt, sizeof(halt)), 0xCD57);
}

TEST_CASE("iso15693_encode puts each pair of bits in a pulse position") {
    // The bit pairs are 0, 1, 2 and 3, starting with the least significant
    const uint8_t data[] = {0b11100100};
    uint8_t coded[iso15693_coded_tx_length(1)];
    iso15693_encode(data, sizeof(data), coded);
    const uint8_t expected[] = {0x21, 0x02, 0x08, 0x20, 0x80, 0x04};
    CHECK_EQ(memcmp(coded, expected, sizeof(expected)), 0);
}

TEST_CASE("iso15693_decode reads a Manchester coded frame") {
    // Start of frame 10111 (0x17), 0xA5 as symbols and the end of frame 0x1D, least significant bit first
    uint32_t stream = 0x17;
    size_t position = 5;
    for (int bit = 0; bit < 8; bit++) {
        const uint32_t symbol = ((0xA5 >> bit) & 1) != 0 ? 0b10 : 0b01;
        stream |= symbol << position;
        position += 2;
    }
    stream |= 0x1DU << position;
    uint8_t coded[4];
    memcpy(coded, &stream, sizeof(coded));

    uint8_t data[2] = {};
    size_t length = 0;
    CHECK_EQ(iso15693_decode(coded, sizeof(coded), data, sizeof(data), &length), ERROR_NONE);
    CHECK_EQ(length, 1);
    CHECK_EQ(data[0], 0xA5);

    CHECK_EQ(iso15693_decode(coded, sizeof(coded), data, 0, &length), ERROR_BUFFER_OVERFLOW);
    coded[0] ^= 1;
    CHECK_EQ(iso15693_decode(coded, sizeof(coded), data, sizeof(data), &length), ERROR_IO);
    CHECK_EQ(iso15693_decode(coded, 0, data, sizeof(data), &length), ERROR_IO);
}
