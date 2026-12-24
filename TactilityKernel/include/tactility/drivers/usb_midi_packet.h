// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <tactility/drivers/midi.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

// The event packets of USB MIDI 1.0, for drivers of both sides of the connection

#define USB_MIDI_PACKET_SIZE 4
#define USB_MIDI_CABLE_COUNT 16

/** @return ERROR_NONE to continue, any other error ends usb_midi_encode() */
typedef error_t (*UsbMidiPacketWriter)(void* context, const uint8_t packet[USB_MIDI_PACKET_SIZE]);

/**
 * Converts complete messages to event packets.
 * @param[in] cable 0 to 15
 * @param[in] writer called for every packet
 * @param[in] context passed to @a writer
 * @retval ERROR_INVALID_ARGUMENT @a data has an incomplete or invalid message. The valid messages were written.
 * @return ERROR_NONE, or the error of @a writer
 */
error_t usb_midi_encode(uint8_t cable, const uint8_t* data, size_t length, UsbMidiPacketWriter writer, void* context);

/**
 * Emits the messages of received event packets. An incomplete packet at the end is ignored.
 * @param[in,out] parsers USB_MIDI_CABLE_COUNT parsers, which belong to the connection
 * @param[in] device the port
 */
void usb_midi_receive(struct MidiParser* parsers, struct Device* device, const uint8_t* packets, size_t length);

#ifdef __cplusplus
}
#endif
