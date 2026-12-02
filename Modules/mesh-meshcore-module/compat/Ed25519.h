// SPDX-License-Identifier: Apache-2.0
// The Ed25519 API of the Arduino Crypto library that the MeshCore library uses
#pragma once

#include <cstddef>
#include <cstdint>

class Ed25519 {
public:
    static bool verify(const uint8_t signature[64], const uint8_t publicKey[32], const void* message, size_t length);
};
