// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

/**
 * Whether the last frame in this buffer was received completely.
 * Only valid while the DVP driver doesn't own the buffer.
 */
bool dvp_is_frame_complete(const uint8_t* buffer);
