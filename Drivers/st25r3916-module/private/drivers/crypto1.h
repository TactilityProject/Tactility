// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

/** The cipher of MIFARE Classic tags. Bits are in the order of transmission, so bit 0 of a value goes first. */
struct Crypto1 {
    /** 48 bits, the oldest one is bit 0 */
    uint64_t state = 0;
};

/** @param[in] key the 6 bytes of the key */
void crypto1_init(Crypto1& cipher, const uint8_t key[6]);

/** The next bit of the key stream. It also encrypts the parity bit of the byte that was processed last. */
bool crypto1_peek_bit(const Crypto1& cipher);

/**
 * Generates key stream while a value is mixed into the state.
 * @param[in] input the value, or 0
 * @param[in] input_encrypted whether the input is encrypted with the key stream that this generates
 * @param[in] bits the number of bits
 * @return the key stream
 */
uint32_t crypto1_next(Crypto1& cipher, uint32_t input, bool input_encrypted, int bits);

/** Advances the number generator of a tag, from which both sides derive their answers */
uint32_t crypto1_advance_nonce(uint32_t nonce, int steps);
