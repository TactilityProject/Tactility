// SPDX-License-Identifier: Apache-2.0
#include <drivers/crypto1.h>

#include <bit>

constexpr int STATE_BITS = 48;
/** The bits of the state that make up the next one */
constexpr uint64_t FEEDBACK_MASK = 0x0E88'2B0A'D621;

/** Looks up every other bit of 8 bits of the state in a table */
static uint32_t filter_part(uint64_t state, int offset, uint32_t table) {
    const auto bits = static_cast<uint32_t>(state >> offset);
    const uint32_t index = (bits & 1) | ((bits >> 1) & 2) | ((bits >> 2) & 4) | ((bits >> 3) & 8);
    return (table >> index) & 1;
}

void crypto1_init(Crypto1& cipher, const uint8_t key[6]) {
    cipher.state = 0;
    for (int i = 0; i < 6; i++) {
        cipher.state |= static_cast<uint64_t>(key[i]) << (i * 8);
    }
}

bool crypto1_peek_bit(const Crypto1& cipher) {
    constexpr uint32_t table_a = 0xB48E;
    constexpr uint32_t table_b = 0x9E98;
    constexpr uint32_t table_c = 0xEC57E80A;
    const uint32_t index = filter_part(cipher.state, 9, table_a) |
        (filter_part(cipher.state, 17, table_b) << 1) |
        (filter_part(cipher.state, 25, table_b) << 2) |
        (filter_part(cipher.state, 33, table_a) << 3) |
        (filter_part(cipher.state, 41, table_b) << 4);
    return ((table_c >> index) & 1) != 0;
}

uint32_t crypto1_next(Crypto1& cipher, uint32_t input, bool input_encrypted, int bits) {
    uint32_t stream = 0;
    for (int i = 0; i < bits; i++) {
        const uint32_t stream_bit = crypto1_peek_bit(cipher) ? 1 : 0;
        stream |= stream_bit << i;
        uint64_t next = std::popcount(cipher.state & FEEDBACK_MASK) & 1;
        next ^= (input >> i) & 1;
        if (input_encrypted) next ^= stream_bit;
        cipher.state = (cipher.state >> 1) | (next << (STATE_BITS - 1));
    }
    return stream;
}

uint32_t crypto1_advance_nonce(uint32_t nonce, int steps) {
    for (int i = 0; i < steps; i++) {
        const uint32_t next = ((nonce >> 16) ^ (nonce >> 18) ^ (nonce >> 19) ^ (nonce >> 21)) & 1;
        nonce = (nonce >> 1) | (next << 31);
    }
    return nonce;
}
