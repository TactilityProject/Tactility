// SPDX-License-Identifier: Apache-2.0
#include <drivers/iso15693_coding.h>

constexpr uint8_t TX_START_OF_FRAME = 0x21;
constexpr uint8_t TX_END_OF_FRAME = 0x04;
constexpr size_t RX_START_OF_FRAME_BITS = 5;
constexpr uint8_t RX_START_OF_FRAME = 0x17;

void iso15693_encode(const uint8_t* data, size_t length, uint8_t* coded) {
    *coded++ = TX_START_OF_FRAME;
    for (size_t i = 0; i < length; i++) {
        // Each pair of bits is one pulse, in the second half of one of 4 periods
        for (int shift = 0; shift < 8; shift += 2) {
            const int value = (data[i] >> shift) & 0x03;
            *coded++ = static_cast<uint8_t>(0x02 << (value * 2));
        }
    }
    *coded = TX_END_OF_FRAME;
}

static uint8_t get_bit(const uint8_t* data, size_t index) {
    return (data[index / 8] >> (index % 8)) & 1;
}

error_t iso15693_decode(const uint8_t* coded, size_t coded_length, uint8_t* data, size_t capacity, size_t* length) {
    if (coded_length == 0 || (coded[0] & 0x1F) != RX_START_OF_FRAME) return ERROR_IO;

    const size_t coded_bits = coded_length * 8;
    size_t bits = 0;
    uint8_t value = 0;
    for (size_t i = RX_START_OF_FRAME_BITS; i + 1 < coded_bits; i += 2) {
        const uint8_t first = get_bit(coded, i);
        const uint8_t second = get_bit(coded, i + 1);
        // The end of frame starts with a zero, which is followed by an invalid symbol
        if (first == second) break;
        value |= static_cast<uint8_t>(second << (bits % 8));
        bits++;
        if (bits % 8 == 0) {
            if (bits / 8 > capacity) return ERROR_BUFFER_OVERFLOW;
            data[bits / 8 - 1] = value;
            value = 0;
        }
    }
    *length = bits / 8;
    return ERROR_NONE;
}
