// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

#include <tactility/error.h>

/** Preamble, start code, length, length checksum and frame identifier, then the data checksum and postamble */
constexpr size_t PN532_FRAME_OVERHEAD = 8;
/** The longest data of a normal information frame, without the frame identifier */
constexpr size_t PN532_FRAME_MAX_DATA = 254;
constexpr size_t PN532_ACK_LENGTH = 6;
extern const uint8_t PN532_ACK[PN532_ACK_LENGTH];

/**
 * Wraps a command and its parameters in a frame.
 * @param[out] frame receives data_length + PN532_FRAME_OVERHEAD bytes
 * @return the length of the frame
 */
size_t pn532_frame_encode(const uint8_t* data, size_t data_length, uint8_t* frame);

/**
 * Finds the data in a frame from the PN532.
 * @param[in] command the command that the frame responds to
 * @param[out] data points into the frame, after the response code
 * @retval ERROR_BUFFER_OVERFLOW when the frame continues after frame_length
 * @retval ERROR_IO when it isn't a valid response to the command
 */
error_t pn532_frame_decode(const uint8_t* frame, size_t frame_length, uint8_t command, const uint8_t** data, size_t* data_length);
