// SPDX-License-Identifier: Apache-2.0
// The AES-128 API of the Arduino Crypto library that the MeshCore library uses, on PSA Crypto
#pragma once

#include <psa/crypto.h>

#include <cstddef>
#include <cstdint>

class AES128 {
    psa_key_id_t encryptKey = PSA_KEY_ID_NULL;
    psa_key_id_t decryptKey = PSA_KEY_ID_NULL;

    void clear();

public:
    AES128() = default;
    AES128(const AES128&) = delete;
    AES128& operator=(const AES128&) = delete;
    ~AES128() { clear(); }

    bool setKey(const uint8_t* key, size_t length);
    void encryptBlock(uint8_t* output, const uint8_t* input);
    void decryptBlock(uint8_t* output, const uint8_t* input);
};
