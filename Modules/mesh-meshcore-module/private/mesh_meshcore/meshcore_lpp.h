// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <mesh/mesh.h>

#include <cstddef>
#include <cstdint>

/** The Cayenne LPP channel of this node's own values, as MeshCore uses it */
constexpr uint8_t MESHCORE_LPP_CHANNEL_SELF = 1;

/**
 * Decode Cayenne LPP telemetry: the location, the battery and the environment sensors. The battery is read from the
 * channel of the node itself, the other values from the first channel that has them.
 * Decoding stops at a type of unknown size, and trailing zero padding is ignored.
 */
void meshcore_lpp_decode(const uint8_t* data, size_t length, MeshTelemetry* telemetry);

/**
 * Encode the battery voltage and the location of @a telemetry as Cayenne LPP on the channel of the node itself.
 * @return the number of bytes written, 0 when they don't fit in @a capacity
 */
size_t meshcore_lpp_encode(const MeshTelemetry& telemetry, uint8_t* data, size_t capacity);
