// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/ble_midi_packet.h>

#include <algorithm>
#include <cstring>

namespace {

constexpr uint8_t HIGH_BIT = 0x80;

/** @return the size of a message other than SysEx */
size_t get_message_size(uint8_t status) {
    if (status < 0xF0) {
        const uint8_t type = status & 0xF0;
        return type == 0xC0 || type == 0xD0 ? 2 : 3;
    }
    switch (status) {
        case 0xF1:
        case 0xF3:
            return 2;
        case 0xF2:
            return 3;
        default:
            return 1;
    }
}

/** A packet has a header with the high bits of the timestamp. The low bits come before every status byte. */
struct Encoder {
    size_t packet_size;
    uint8_t header;
    uint8_t timestamp;
    BleMidiPacketWriter writer;
    void* context;
    error_t error = ERROR_NONE;
    size_t length = 0;
    uint8_t packet[BLE_MIDI_PACKET_SIZE_MAX] {};

    void flush() {
        if (length > 0 && error == ERROR_NONE) {
            error = writer(context, packet, length);
        }
        length = 0;
    }

    /** Adds bytes that must be in the same packet */
    void add(const uint8_t* data, size_t size) {
        const bool has_status = (data[0] & HIGH_BIT) != 0;
        if (length + size + (has_status ? 1 : 0) > packet_size) {
            flush();
        }
        if (length == 0) {
            packet[length++] = header;
        }
        if (has_status) {
            packet[length++] = timestamp;
        }
        memcpy(packet + length, data, size);
        length += size;
    }
};

const MidiParserCallbacks ENCODER_CALLBACKS = {
    .on_message = [](void* context, uint8_t status, uint8_t data1, uint8_t data2) {
        const uint8_t message[] = { status, data1, data2 };
        static_cast<Encoder*>(context)->add(message, get_message_size(status));
    },
    .on_sysex = [](void* context, uint8_t /*flags*/, const uint8_t* data, size_t length) {
        for (size_t i = 0; i < length; i++) {
            static_cast<Encoder*>(context)->add(data + i, 1);
        }
    },
};

} // namespace

extern "C" {

error_t ble_midi_encode(const uint8_t* data, size_t length, size_t packet_size, uint32_t timestamp_ms, BleMidiPacketWriter writer, void* context) {
    if (packet_size < BLE_MIDI_PACKET_SIZE_MIN) {
        return ERROR_INVALID_ARGUMENT;
    }
    Encoder encoder {
        .packet_size = ::std::min<size_t>(packet_size, BLE_MIDI_PACKET_SIZE_MAX),
        .header = static_cast<uint8_t>(HIGH_BIT | ((timestamp_ms >> 7) & 0x3F)),
        .timestamp = static_cast<uint8_t>(HIGH_BIT | (timestamp_ms & 0x7F)),
        .writer = writer,
        .context = context,
    };
    MidiParser parser {};
    const bool valid = midi_parser_feed(&parser, data, length, &ENCODER_CALLBACKS, &encoder);
    encoder.flush();
    if (encoder.error != ERROR_NONE) {
        return encoder.error;
    }
    return valid && midi_parser_is_idle(&parser) ? ERROR_NONE : ERROR_INVALID_ARGUMENT;
}

void ble_midi_receive(MidiParser* parser, Device* device, const uint8_t* packet, size_t length) {
    if (length == 0 || (packet[0] & HIGH_BIT) == 0) {
        return;
    }
    // The first byte with the high bit after a message is a timestamp, and the one after it a status byte
    bool after_timestamp = false;
    for (size_t i = 1; i < length; i++) {
        if ((packet[i] & HIGH_BIT) != 0 && !after_timestamp) {
            after_timestamp = true;
            continue;
        }
        after_timestamp = false;
        midi_parser_receive(parser, device, 0, packet + i, 1);
    }
}

}
