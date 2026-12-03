// SPDX-License-Identifier: Apache-2.0
// The SHA-256 API of the Arduino Crypto library that the MeshCore library uses, on PSA Crypto
#pragma once

#include <psa/crypto.h>

#include <cstddef>
#include <cstdint>

class SHA256 {
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    psa_mac_operation_t mac = PSA_MAC_OPERATION_INIT;
    psa_key_id_t macKey = PSA_KEY_ID_NULL;
    bool hmac = false;

    void clear();

public:
    SHA256();
    SHA256(const SHA256&) = delete;
    SHA256& operator=(const SHA256&) = delete;
    ~SHA256() { clear(); }

    void reset();
    void update(const void* data, size_t length);
    /** Writes the first @a length bytes of the hash */
    void finalize(void* output, size_t length);
    void resetHMAC(const void* key, size_t keyLength);
    /** Writes the first @a length bytes of the HMAC that resetHMAC() started */
    void finalizeHMAC(const void* key, size_t keyLength, void* output, size_t length);
};
