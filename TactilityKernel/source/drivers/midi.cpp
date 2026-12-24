// SPDX-License-Identifier: Apache-2.0
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/driver.h>
#include <tactility/drivers/midi.h>
#include <tactility/time.h>

#include <cstring>

#define MIDI_DRIVER_API(device) (static_cast<const MidiApi*>(device_get_driver(device)->api))

static EventChannel event_channel = { .name = "midi", .max_size = sizeof(MidiEvent), .internal = nullptr };
static EventChannel sysex_event_channel = { .name = "midi_sysex", .max_size = sizeof(MidiSysexEvent), .internal = nullptr };

namespace {

constexpr uint8_t STATUS_FIRST = 0x80;
constexpr uint8_t STATUS_SYSTEM_FIRST = 0xF0;
constexpr uint8_t STATUS_SYSEX_START = 0xF0;
constexpr uint8_t STATUS_TIME_CODE = 0xF1;
constexpr uint8_t STATUS_SONG_POSITION = 0xF2;
constexpr uint8_t STATUS_SONG_SELECT = 0xF3;
constexpr uint8_t STATUS_TUNE_REQUEST = 0xF6;
constexpr uint8_t STATUS_SYSEX_END = 0xF7;
constexpr uint8_t STATUS_REAL_TIME_FIRST = 0xF8;
constexpr uint8_t STATUS_UNDEFINED_REAL_TIME_1 = 0xF9;
constexpr uint8_t STATUS_UNDEFINED_REAL_TIME_2 = 0xFD;
constexpr uint8_t STATUS_ACTIVE_SENSING = 0xFE;

/** @return the number of data bytes of a channel message or system common message, or -1 when undefined */
int get_data_length(uint8_t status) {
    if (status < STATUS_SYSTEM_FIRST) {
        const uint8_t type = status & 0xF0;
        return type == 0xC0 || type == 0xD0 ? 1 : 2;
    }
    switch (status) {
        case STATUS_TIME_CODE:
        case STATUS_SONG_SELECT:
            return 1;
        case STATUS_SONG_POSITION:
            return 2;
        case STATUS_TUNE_REQUEST:
            return 0;
        default:
            return -1;
    }
}

void add_sysex_byte(MidiParser* parser, uint8_t byte, const MidiParserCallbacks* callbacks, void* context) {
    parser->sysex[parser->sysex_length++] = byte;
    if (byte == STATUS_SYSEX_END) {
        parser->sysex_flags |= MIDI_SYSEX_FLAG_LAST;
        parser->in_sysex = false;
    } else if (parser->sysex_length < MIDI_SYSEX_CHUNK_SIZE) {
        return;
    }
    if (callbacks != nullptr) {
        callbacks->on_sysex(context, parser->sysex_flags, parser->sysex, parser->sysex_length);
    }
    parser->sysex_flags = 0;
    parser->sysex_length = 0;
}

void finish_message(MidiParser* parser, const MidiParserCallbacks* callbacks, void* context) {
    if (callbacks != nullptr) {
        callbacks->on_message(context, parser->status, parser->data[0], parser->data[1]);
    }
    parser->in_message = false;
    parser->data_count = 0;
    parser->data[0] = 0;
    parser->data[1] = 0;
    // Running status only exists for channel messages
    if (parser->status >= STATUS_SYSTEM_FIRST) {
        parser->status = 0;
    }
}

/** @return false when the byte was ignored, or when it aborted a message */
bool parse_status(MidiParser* parser, uint8_t byte, const MidiParserCallbacks* callbacks, void* context) {
    if (parser->in_sysex && byte == STATUS_SYSEX_END) {
        add_sysex_byte(parser, byte, callbacks, context);
        return true;
    }
    const bool was_idle = midi_parser_is_idle(parser);
    *parser = {};
    if (byte == STATUS_SYSEX_START) {
        parser->in_sysex = true;
        parser->sysex_flags = MIDI_SYSEX_FLAG_FIRST;
        add_sysex_byte(parser, byte, callbacks, context);
        return was_idle;
    }
    const int data_length = get_data_length(byte);
    if (data_length < 0) {
        return false;
    }
    parser->status = byte;
    parser->in_message = true;
    if (data_length == 0) {
        finish_message(parser, callbacks, context);
    }
    return was_idle;
}

bool parse_byte(MidiParser* parser, uint8_t byte, const MidiParserCallbacks* callbacks, void* context) {
    if (byte >= STATUS_REAL_TIME_FIRST) {
        if (byte == STATUS_UNDEFINED_REAL_TIME_1 || byte == STATUS_UNDEFINED_REAL_TIME_2) {
            return false;
        }
        if (callbacks != nullptr) {
            callbacks->on_message(context, byte, 0, 0);
        }
        return true;
    }
    if (byte >= STATUS_FIRST) {
        return parse_status(parser, byte, callbacks, context);
    }
    if (parser->in_sysex) {
        add_sysex_byte(parser, byte, callbacks, context);
        return true;
    }
    if (parser->status == 0) {
        return false;
    }
    parser->in_message = true;
    parser->data[parser->data_count++] = byte;
    if (parser->data_count == get_data_length(parser->status)) {
        finish_message(parser, callbacks, context);
    }
    return true;
}

struct Receiver {
    Device* device;
    uint8_t cable;
};

const MidiParserCallbacks RECEIVER_CALLBACKS = {
    .on_message = [](void* context, uint8_t status, uint8_t data1, uint8_t data2) {
        const auto* receiver = static_cast<Receiver*>(context);
        midi_event_emit(receiver->device, receiver->cable, status, data1, data2);
    },
    .on_sysex = [](void* context, uint8_t flags, const uint8_t* data, size_t length) {
        const auto* receiver = static_cast<Receiver*>(context);
        midi_sysex_event_emit(receiver->device, receiver->cable, flags, data, length);
    },
};

} // namespace

extern "C" {

const DeviceType MIDI_TYPE = {
    .name = "midi",
};

error_t midi_get_info(Device* device, MidiInfo* out_info) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return MIDI_DRIVER_API(device)->get_info(device, out_info);
}

error_t midi_send(Device* device, uint8_t cable, const uint8_t* data, size_t length) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* api = MIDI_DRIVER_API(device);
    MidiInfo info;
    const error_t error = api->get_info(device, &info);
    if (error != ERROR_NONE) {
        return error;
    }
    if ((info.capabilities & MIDI_CAPABILITY_OUTPUT) == 0) {
        return ERROR_NOT_SUPPORTED;
    }
    MidiParser parser {};
    if (cable >= info.output_cable_count || !midi_parser_feed(&parser, data, length, nullptr, nullptr) || !midi_parser_is_idle(&parser)) {
        return ERROR_INVALID_ARGUMENT;
    }
    return api->send(device, cable, data, length);
}

EventChannel* midi_event_channel(void) {
    return &event_channel;
}

EventChannel* midi_sysex_event_channel(void) {
    return &sysex_event_channel;
}

error_t midi_event_emit(Device* device, uint8_t cable, uint8_t status, uint8_t data1, uint8_t data2) {
    if (status == STATUS_ACTIVE_SENSING) {
        return ERROR_NONE;
    }
    const MidiEvent event {
        .timestamp = get_micros_since_boot(),
        .cable = cable,
        .status = status,
        .data1 = data1,
        .data2 = data2,
    };
    return event_emit(&event_channel, device, &event, sizeof(event));
}

error_t midi_sysex_event_emit(Device* device, uint8_t cable, uint8_t flags, const uint8_t* data, size_t length) {
    if (length > MIDI_SYSEX_CHUNK_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }
    MidiSysexEvent event {
        .timestamp = get_micros_since_boot(),
        .cable = cable,
        .flags = flags,
        .length = static_cast<uint8_t>(length),
        .data = {},
    };
    memcpy(event.data, data, length);
    return event_emit(&sysex_event_channel, device, &event, sizeof(event));
}

bool midi_parser_feed(MidiParser* parser, const uint8_t* data, size_t length, const MidiParserCallbacks* callbacks, void* context) {
    bool valid = true;
    for (size_t i = 0; i < length; i++) {
        valid &= parse_byte(parser, data[i], callbacks, context);
    }
    return valid;
}

bool midi_parser_is_idle(const MidiParser* parser) {
    return !parser->in_sysex && !parser->in_message;
}

void midi_parser_receive(MidiParser* parser, Device* device, uint8_t cable, const uint8_t* data, size_t length) {
    Receiver receiver { .device = device, .cable = cable };
    midi_parser_feed(parser, data, length, &RECEIVER_CALLBACKS, &receiver);
}

}
