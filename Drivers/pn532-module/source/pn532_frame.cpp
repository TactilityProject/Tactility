// SPDX-License-Identifier: Apache-2.0
#include <drivers/pn532_frame.h>

#include <cstring>

constexpr uint8_t HOST_TO_PN532 = 0xD4;
constexpr uint8_t PN532_TO_HOST = 0xD5;
/** Preamble, start code, length and length checksum */
constexpr size_t HEADER_LENGTH = 5;

const uint8_t PN532_ACK[PN532_ACK_LENGTH] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};

size_t pn532_frame_encode(const uint8_t* data, size_t data_length, uint8_t* frame) {
    const auto length = static_cast<uint8_t>(data_length + 1);
    frame[0] = 0x00;
    frame[1] = 0x00;
    frame[2] = 0xFF;
    frame[3] = length;
    frame[4] = static_cast<uint8_t>(-length);
    frame[5] = HOST_TO_PN532;
    memcpy(frame + 6, data, data_length);
    uint8_t sum = HOST_TO_PN532;
    for (size_t i = 0; i < data_length; i++) {
        sum += data[i];
    }
    frame[6 + data_length] = static_cast<uint8_t>(-sum);
    frame[7 + data_length] = 0x00;
    return data_length + PN532_FRAME_OVERHEAD;
}

error_t pn532_frame_decode(const uint8_t* frame, size_t frame_length, uint8_t command, const uint8_t** data, size_t* data_length) {
    if (frame_length < HEADER_LENGTH || frame[0] != 0x00 || frame[1] != 0x00 || frame[2] != 0xFF) {
        return ERROR_IO;
    }
    const size_t length = frame[3];
    if (static_cast<uint8_t>(frame[3] + frame[4]) != 0 || length < 2) {
        return ERROR_IO;
    }
    if (HEADER_LENGTH + length + 2 > frame_length) {
        return ERROR_BUFFER_OVERFLOW;
    }
    uint8_t sum = 0;
    for (size_t i = 0; i <= length; i++) {
        sum += frame[HEADER_LENGTH + i];
    }
    if (sum != 0 || frame[HEADER_LENGTH] != PN532_TO_HOST || frame[HEADER_LENGTH + 1] != static_cast<uint8_t>(command + 1)) {
        return ERROR_IO;
    }
    *data = frame + HEADER_LENGTH + 2;
    *data_length = length - 2;
    return ERROR_NONE;
}
