// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/usb_midi_packet.h>

#include <algorithm>
#include <cstring>

namespace {

/** The number of MIDI bytes in an event packet per code index number */
constexpr uint8_t MESSAGE_SIZES[] = { 0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1 };
constexpr uint8_t CODE_INDEX_SYSEX = 0x04;
constexpr uint8_t CODE_INDEX_SINGLE_BYTE = 0x0F;

struct Encoder {
    uint8_t cable;
    UsbMidiPacketWriter writer;
    void* context;
    error_t error = ERROR_NONE;

    void write(uint8_t code_index, const uint8_t* data, size_t size) {
        if (error != ERROR_NONE) {
            return;
        }
        uint8_t packet[USB_MIDI_PACKET_SIZE] { static_cast<uint8_t>((cable << 4) | code_index) };
        memcpy(packet + 1, data, size);
        error = writer(context, packet);
    }
};

uint8_t get_code_index(uint8_t status) {
    if (status < 0xF0) {
        return status >> 4;
    }
    switch (status) {
        case 0xF1:
        case 0xF3:
            return 0x02;
        case 0xF2:
            return 0x03;
        case 0xF6:
            return 0x05;
        default:
            return CODE_INDEX_SINGLE_BYTE;
    }
}

// Only the last chunk can end with an event packet that isn't full
static_assert(MIDI_SYSEX_CHUNK_SIZE % 3 == 0);

const MidiParserCallbacks ENCODER_CALLBACKS = {
    .on_message = [](void* context, uint8_t status, uint8_t data1, uint8_t data2) {
        const uint8_t message[] = { status, data1, data2 };
        const uint8_t code_index = get_code_index(status);
        static_cast<Encoder*>(context)->write(code_index, message, MESSAGE_SIZES[code_index]);
    },
    .on_sysex = [](void* context, uint8_t flags, const uint8_t* data, size_t length) {
        for (size_t i = 0; i < length; i += 3) {
            const size_t size = ::std::min<size_t>(3, length - i);
            const bool is_end = (flags & MIDI_SYSEX_FLAG_LAST) != 0 && i + size == length;
            // The code index numbers 5, 6 and 7 end a message with 1, 2 and 3 bytes
            const auto code_index = is_end ? static_cast<uint8_t>(CODE_INDEX_SYSEX + size) : CODE_INDEX_SYSEX;
            static_cast<Encoder*>(context)->write(code_index, data + i, size);
        }
    },
};

} // namespace

extern "C" {

error_t usb_midi_encode(uint8_t cable, const uint8_t* data, size_t length, UsbMidiPacketWriter writer, void* context) {
    Encoder encoder { .cable = cable, .writer = writer, .context = context };
    MidiParser parser {};
    const bool valid = midi_parser_feed(&parser, data, length, &ENCODER_CALLBACKS, &encoder);
    if (encoder.error != ERROR_NONE) {
        return encoder.error;
    }
    return valid && midi_parser_is_idle(&parser) ? ERROR_NONE : ERROR_INVALID_ARGUMENT;
}

void usb_midi_receive(MidiParser* parsers, Device* device, const uint8_t* packets, size_t length) {
    for (size_t i = 0; i + USB_MIDI_PACKET_SIZE <= length; i += USB_MIDI_PACKET_SIZE) {
        const uint8_t cable = packets[i] >> 4;
        midi_parser_receive(&parsers[cable], device, cable, packets + i + 1, MESSAGE_SIZES[packets[i] & 0x0F]);
    }
}

}
