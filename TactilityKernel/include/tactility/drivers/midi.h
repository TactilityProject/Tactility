// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>
#include <tactility/event.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct DeviceType;

/**
 * A MIDI port: one connection that receives messages, sends messages or both.
 * The device exists while the port is connected.
 */
extern const struct DeviceType MIDI_TYPE;

// region Ports

/** The port receives messages, which arrive in midi_event_channel() and midi_sysex_event_channel() */
#define MIDI_CAPABILITY_INPUT (1U << 0)
/** The port sends messages with midi_send() */
#define MIDI_CAPABILITY_OUTPUT (1U << 1)

struct MidiInfo {
    /** MIDI_CAPABILITY_* bits */
    uint32_t capabilities;
    /** The number of cables (virtual ports) that receive, 0 without MIDI_CAPABILITY_INPUT */
    uint8_t input_cable_count;
    /** The number of cables (virtual ports) that send, 0 without MIDI_CAPABILITY_OUTPUT */
    uint8_t output_cable_count;
};

/** The `api` of a driver for MIDI ports */
struct MidiApi {
    error_t (*get_info)(struct Device* device, struct MidiInfo* out_info);
    /**
     * Only called for a port with MIDI_CAPABILITY_OUTPUT, with an existing cable and complete messages.
     * Several tasks can call it at the same time.
     */
    error_t (*send)(struct Device* device, uint8_t cable, const uint8_t* data, size_t length);
};

error_t midi_get_info(struct Device* device, struct MidiInfo* out_info);

/**
 * Sends messages. It can block, so don't call it from a callback of a MIDI channel.
 * @param[in] device the port
 * @param[in] cable the cable, 0 for ports with a single cable
 * @param[in] data one or more complete messages that each start with their status byte.
 * A SysEx message starts with 0xF0 and ends with 0xF7.
 * @param[in] length the size of @a data in bytes
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_SUPPORTED the port can't send
 * @retval ERROR_INVALID_ARGUMENT the cable doesn't exist, or @a data has an incomplete or invalid message
 * @retval ERROR_TIMEOUT the other side didn't accept the data in time
 */
error_t midi_send(struct Device* device, uint8_t cable, const uint8_t* data, size_t length);

// endregion

// region Events

/** A message other than SysEx */
struct MidiEvent {
    /** Microseconds since boot, set when the event is emitted */
    uint64_t timestamp;
    uint8_t cable;
    /**
     * For channel messages (below 0xF0) the high 4 bits are the type and the low 4 bits the channel (0 to 15).
     * Types: 0x80 note off, 0x90 note on, 0xA0 key pressure, 0xB0 control change, 0xC0 program change,
     * 0xD0 channel pressure, 0xE0 pitch bend.
     */
    uint8_t status;
    /** The data bytes, 0 when the message doesn't have them */
    uint8_t data1;
    uint8_t data2;
};

/** The size of a full SysEx chunk */
#define MIDI_SYSEX_CHUNK_SIZE 48

/** The chunk starts a message, with the byte 0xF0. An earlier message without a last chunk was aborted. */
#define MIDI_SYSEX_FLAG_FIRST (1U << 0)
/** The chunk ends a message, with the byte 0xF7 */
#define MIDI_SYSEX_FLAG_LAST (1U << 1)

/** A part of a SysEx message. The chunks of a cable put together are the bytes of the message, from 0xF0 to 0xF7. */
struct MidiSysexEvent {
    /** Microseconds since boot, set when the event is emitted */
    uint64_t timestamp;
    uint8_t cable;
    /** MIDI_SYSEX_FLAG_* bits */
    uint8_t flags;
    /** The number of bytes in @a data */
    uint8_t length;
    uint8_t data[MIDI_SYSEX_CHUNK_SIZE];
};

/** A queue depth for midi_event_channel() that holds bursts such as chords and controller sweeps */
#define MIDI_EVENT_QUEUE_CAPACITY 32

/**
 * The channel of the received messages of all ports, with the port as source and a MidiEvent as data.
 * Active Sensing messages are left out.
 * Callbacks run on the task of the transport, so they must not block or call midi_send().
 * Unsubscribe from a port on its DEVICE_EVENT_STOPPING: the next connection can reuse the same device pointer.
 */
struct EventChannel* midi_event_channel(void);

/**
 * The channel of the received SysEx messages of all ports, with the port as source and a MidiSysexEvent as data.
 * The rules of midi_event_channel() apply. Discard an incomplete message when event_take_lost() returns true.
 */
struct EventChannel* midi_sysex_event_channel(void);

// endregion

// region For drivers

/** Emits a message other than SysEx. Active Sensing is ignored. */
error_t midi_event_emit(struct Device* device, uint8_t cable, uint8_t status, uint8_t data1, uint8_t data2);

/**
 * Emits a chunk of a SysEx message.
 * @param[in] flags MIDI_SYSEX_FLAG_* bits
 * @param[in] length at most MIDI_SYSEX_CHUNK_SIZE
 */
error_t midi_sysex_event_emit(struct Device* device, uint8_t cable, uint8_t flags, const uint8_t* data, size_t length);

/**
 * Splits a stream of MIDI bytes into messages. A stream needs a parser of its own, e.g. one per cable.
 * Initialize it with zeroes. The fields are for internal use only.
 */
struct MidiParser {
    uint8_t status;
    uint8_t data[2];
    uint8_t data_count;
    bool in_message;
    bool in_sysex;
    uint8_t sysex_flags;
    uint8_t sysex_length;
    uint8_t sysex[MIDI_SYSEX_CHUNK_SIZE];
};

struct MidiParserCallbacks {
    /** A message other than SysEx, with 0 for the data bytes that it doesn't have */
    void (*on_message)(void* context, uint8_t status, uint8_t data1, uint8_t data2);
    /** A chunk of a SysEx message. Only the last chunk has less than MIDI_SYSEX_CHUNK_SIZE bytes. */
    void (*on_sysex)(void* context, uint8_t flags, const uint8_t* data, size_t length);
};

/**
 * Parses the next bytes of a stream, which can start and end in the middle of a message.
 * Supports running status and real-time messages inside other messages.
 * @param[in] callbacks receives the messages, or NULL to only check the bytes
 * @param[in] context passed to @a callbacks
 * @return false when bytes were ignored because they don't belong to a valid message
 */
bool midi_parser_feed(struct MidiParser* parser, const uint8_t* data, size_t length, const struct MidiParserCallbacks* callbacks, void* context);

/** @return true when the stream isn't in the middle of a message */
bool midi_parser_is_idle(const struct MidiParser* parser);

/** Parses the next received bytes of a port and emits the messages as events */
void midi_parser_receive(struct MidiParser* parser, struct Device* device, uint8_t cable, const uint8_t* data, size_t length);

// endregion

#ifdef __cplusplus
}
#endif
