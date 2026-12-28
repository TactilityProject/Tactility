// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Fills @a buffer with random bytes that are suitable for keys */
void mesh_random(void* buffer, size_t length);

#ifdef __cplusplus
}
#endif
