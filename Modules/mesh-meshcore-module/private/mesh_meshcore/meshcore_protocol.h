// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <mesh_meshcore/meshcore_crypto.h>

#include <cstddef>
#include <cstdint>

/** The well-known key of the "Public" channel */
extern const uint8_t MESHCORE_PUBLIC_CHANNEL_KEY[16];

/** Key of a hashtag channel (e.g. "#test"): the first 16 bytes of the SHA-256 of its name */
void meshcore_hashtag_channel_key(const char* name, uint8_t key[16]);

/** Key of a region scope: the key of the hashtag channel with the same name, which gets a "#" in front when it has none */
void meshcore_scope_key(const char* name, uint8_t key[16]);

/**
 * The code that identifies a packet as part of a region scope: the first 2 bytes of an HMAC-SHA256 over the payload type
 * and the payload, keyed with the scope's key. 0x0000 and 0xFFFF are reserved, so they are moved to the nearest other code.
 * @return false when the HMAC couldn't be computed, in which case @a code is not set
 */
bool meshcore_transport_code(const uint8_t key[16], uint8_t payloadType, const uint8_t* payload, size_t payloadLength, uint16_t* code);

/**
 * Build the URI that MeshCore apps scan as a QR code to add a contact:
 * meshcore://contact/add?name=<name>&public_key=<hex>&type=<type>
 * @param[in] type the contact type: 1 for a companion, 2 for a repeater, 3 for a room server, 4 for a sensor
 * @return false when it doesn't fit in @a uri
 */
bool meshcore_build_contact_uri(const char* name, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], uint8_t type, char* uri, size_t uriSize);

/** The request type of a telemetry request */
constexpr uint8_t MESHCORE_REQUEST_TELEMETRY = 0x03;
