// SPDX-License-Identifier: Apache-2.0
/** @file curve25519.h
 *
 * @brief Ed25519 signatures (RFC 8032) and X25519 key exchange (RFC 7748).
 *
 * A private key is 32 bytes of crypt_random(). Use separate private keys for signatures and key exchange.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CRYPT_ED25519_KEY_SIZE 32
#define CRYPT_ED25519_SIGNATURE_SIZE 64
#define CRYPT_X25519_KEY_SIZE 32

/** @param[in] private_key the 32 byte seed of RFC 8032 */
void crypt_ed25519_get_public_key(const uint8_t private_key[CRYPT_ED25519_KEY_SIZE], uint8_t public_key[CRYPT_ED25519_KEY_SIZE]);

/**
 * @param[in] private_key the 32 byte seed of RFC 8032
 * @param[in] message can be NULL when @a length is 0
 */
void crypt_ed25519_sign(
    const uint8_t private_key[CRYPT_ED25519_KEY_SIZE],
    const void* message,
    size_t length,
    uint8_t signature[CRYPT_ED25519_SIGNATURE_SIZE]
);

/**
 * @param[in] message can be NULL when @a length is 0
 * @return true when the owner of the public key signed the message.
 * A signature with an S value that isn't in its shortest form is rejected, so nobody can change a signature into another valid one.
 * A public key of low order is rejected, because anyone can make a signature for it.
 */
bool crypt_ed25519_verify(
    const uint8_t public_key[CRYPT_ED25519_KEY_SIZE],
    const void* message,
    size_t length,
    const uint8_t signature[CRYPT_ED25519_SIGNATURE_SIZE]
);

/**
 * @retval ERROR_NONE on success
 * @retval ERROR_RESOURCE the key could not be calculated
 */
error_t crypt_x25519_get_public_key(const uint8_t private_key[CRYPT_X25519_KEY_SIZE], uint8_t public_key[CRYPT_X25519_KEY_SIZE]);

/**
 * @param[out] shared_secret not a key by itself: derive keys from it with crypt_hkdf_sha256()
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT the public key of the peer is not safe to use
 * @retval ERROR_RESOURCE the secret could not be calculated
 */
error_t crypt_x25519_exchange(
    const uint8_t private_key[CRYPT_X25519_KEY_SIZE],
    const uint8_t peer_public_key[CRYPT_X25519_KEY_SIZE],
    uint8_t shared_secret[CRYPT_X25519_KEY_SIZE]
);

#ifdef __cplusplus
}
#endif
