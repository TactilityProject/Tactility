// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

constexpr size_t MESHCORE_PUBLIC_KEY_SIZE = 32;

/**
 * HMAC-SHA256 with a key of any length
 * @return false when the MAC couldn't be computed, in which case @a mac is all zeros
 */
bool meshcore_hmac_sha256(const uint8_t* key, size_t key_length, const uint8_t* data, size_t length, uint8_t mac[32]);

/** SHA-256 truncated to @a hash_size */
void meshcore_sha256(uint8_t* hash, size_t hash_size, const uint8_t* data, size_t length);

/** Fill @a buffer with random bytes */
void meshcore_random(uint8_t* buffer, size_t length);
