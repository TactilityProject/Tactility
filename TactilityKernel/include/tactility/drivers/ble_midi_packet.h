// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <tactility/drivers/midi.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

// The packets of MIDI over Bluetooth Low Energy, for drivers of both sides of the connection

/** The largest packet that ble_midi_encode() makes */
#define BLE_MIDI_PACKET_SIZE_MAX 128
/** The smallest value for the packet size of ble_midi_encode() */
#define BLE_MIDI_PACKET_SIZE_MIN 5

/** @return ERROR_NONE to continue, any other error ends ble_midi_encode() */
typedef error_t (*BleMidiPacketWriter)(void* context, const uint8_t* packet, size_t length);

/**
 * Converts complete messages to packets.
 * @param[in] packet_size the size that fits in a notification, at least BLE_MIDI_PACKET_SIZE_MIN
 * @param[in] timestamp_ms the time of the messages in milliseconds, of which the lowest 13 bits are sent
 * @param[in] writer called for every packet
 * @param[in] context passed to @a writer
 * @retval ERROR_INVALID_ARGUMENT @a packet_size is too small, or @a data has an incomplete or invalid message.
 * In the latter case, the valid messages were written.
 * @return ERROR_NONE, or the error of @a writer
 */
error_t ble_midi_encode(const uint8_t* data, size_t length, size_t packet_size, uint32_t timestamp_ms, BleMidiPacketWriter writer, void* context);

/**
 * Emits the messages of a received packet.
 * @param[in,out] parser the parser of the connection
 * @param[in] device the port
 */
void ble_midi_receive(struct MidiParser* parser, struct Device* device, const uint8_t* packet, size_t length);

#ifdef __cplusplus
}
#endif
