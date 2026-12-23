// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

#include <tactility/error.h>

/*
 * The ST25R3916 has no ISO 15693 framing. It only sends and receives a stream of bits (least significant bit first)
 * that say whether the carrier is modulated during a time slot, so the driver does the coding.
 */

/** @return the length of a sent frame after coding */
constexpr size_t iso15693_coded_tx_length(size_t length) { return length * 4 + 2; }

/** @return the length of a received frame before decoding, rounded up */
constexpr size_t iso15693_coded_rx_length(size_t length) { return length * 2 + 2; }

/**
 * Codes a frame, including its checksum, with 1 out of 4 pulse positions.
 * @param[out] coded receives iso15693_coded_tx_length(length) bytes
 */
void iso15693_encode(const uint8_t* data, size_t length, uint8_t* coded);

/**
 * Decodes the Manchester code of a response. Decoding ends at the end of frame or at the first invalid symbol,
 * so the caller has to verify the checksum.
 * @retval ERROR_IO when there is no start of frame
 * @retval ERROR_BUFFER_OVERFLOW when the frame doesn't fit
 */
error_t iso15693_decode(const uint8_t* coded, size_t coded_length, uint8_t* data, size_t capacity, size_t* length);
