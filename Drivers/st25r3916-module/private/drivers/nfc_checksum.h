// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

/** The checksum of ISO 14443A frames. It is sent with the least significant byte first. */
uint16_t nfc_crc_iso14443a(const uint8_t* data, size_t length);

/** The checksum of ISO 15693 frames. It is sent with the least significant byte first. */
uint16_t nfc_crc_iso15693(const uint8_t* data, size_t length);

/** The checksum of FeliCa frames. It is sent with the most significant byte first. */
uint16_t nfc_crc_felica(const uint8_t* data, size_t length);
