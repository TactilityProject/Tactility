// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <drivers/crypto1.h>

// The values of a published recording of an authentication with the key FFFFFFFFFFFF, with the first byte as the lowest
TEST_CASE("crypto1 decrypts a recorded authentication") {
    constexpr uint8_t key[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    constexpr uint32_t uid = 0x329B599C;
    constexpr uint32_t tag_nonce = 0x6C16A482;
    constexpr uint32_t encrypted_reader_nonce = 0xCE58E4A1;
    constexpr uint32_t encrypted_reader_answer = 0xE041EA6E;
    constexpr uint32_t encrypted_tag_answer = 0x39F4AD5C;

    Crypto1 cipher;
    crypto1_init(cipher, key);
    crypto1_next(cipher, uid ^ tag_nonce, false, 32);
    crypto1_next(cipher, encrypted_reader_nonce, true, 32);
    CHECK_EQ(crypto1_next(cipher, 0, false, 32) ^ encrypted_reader_answer, crypto1_advance_nonce(tag_nonce, 64));
    CHECK_EQ(crypto1_next(cipher, 0, false, 32) ^ encrypted_tag_answer, crypto1_advance_nonce(tag_nonce, 96));
}
