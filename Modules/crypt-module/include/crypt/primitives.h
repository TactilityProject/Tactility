// SPDX-License-Identifier: Apache-2.0
/** @file primitives.h
 *
 * @brief Cryptographic building blocks with keys from the caller.
 *
 * For protocols that define their own use of them. To store secrets on the device, use crypt.h.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CRYPT_SHA256_SIZE 32
#define CRYPT_AES256_KEY_SIZE 32
#define CRYPT_AES_BLOCK_SIZE 16
/** The longest output of crypt_hkdf_sha256() */
#define CRYPT_HKDF_SHA256_MAX_SIZE (255 * CRYPT_SHA256_SIZE)

/**
 * @brief Fills a buffer with random bytes that are suitable for keys.
 *
 * @warning On ESP32, the hardware only collects enough entropy while Wi-Fi or Bluetooth is on.
 * @param[out] out the buffer to fill
 * @param[in] length the size of the buffer, can be 0
 * @retval ERROR_NONE on success
 * @retval ERROR_RESOURCE the random generator failed, @a out must not be used
 */
error_t crypt_random(void* out, size_t length);

/**
 * @brief Compares secrets in a time that doesn't depend on their content.
 * @return true when both have the same content
 */
bool crypt_equal(const void* left, const void* right, size_t length);

/**
 * @param[in] data can be NULL when @a length is 0
 * @param[out] hash the SHA-256 hash of the data
 * @retval ERROR_NONE on success
 * @retval ERROR_RESOURCE the hash could not be calculated
 */
error_t crypt_sha256(const void* data, size_t length, uint8_t hash[CRYPT_SHA256_SIZE]);

/**
 * Compare a received code with crypt_equal(), not with memcmp().
 * @param[in] key a key of at least 1 byte
 * @param[in] data can be NULL when @a length is 0
 * @param[out] mac the HMAC-SHA256 of the data
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT the key is empty
 * @retval ERROR_RESOURCE the code could not be calculated
 */
error_t crypt_hmac_sha256(const uint8_t* key, size_t key_length, const void* data, size_t length, uint8_t mac[CRYPT_SHA256_SIZE]);

/**
 * @brief Derives keys from a shared secret with HKDF-SHA256 (RFC 5869).
 * @param[in] secret the input key material
 * @param[in] salt can be NULL when @a salt_length is 0
 * @param[in] info can be NULL when @a info_length is 0
 * @param[out] out the derived key material
 * @param[in] out_length 1 to CRYPT_HKDF_SHA256_MAX_SIZE
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT @a out_length is out of range
 * @retval ERROR_RESOURCE the keys could not be derived, @a out must not be used
 */
error_t crypt_hkdf_sha256(
    const uint8_t* secret, size_t secret_length,
    const uint8_t* salt, size_t salt_length,
    const uint8_t* info, size_t info_length,
    uint8_t* out, size_t out_length
);

/**
 * @brief Encrypts with AES-256-CBC, without padding.
 *
 * It doesn't protect against changes: also send a crypt_hmac_sha256() of the IV and the result.
 * @param[in] iv random for every message, see crypt_random()
 * @param[in] in the plain data
 * @param[out] out the encrypted data, must not overlap with @a in
 * @param[in] length the size of both buffers, a multiple of 16 and not 0
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT the length is not valid
 * @retval ERROR_RESOURCE the data could not be encrypted, @a out must not be used
 */
error_t crypt_aes256_cbc_encrypt(
    const uint8_t key[CRYPT_AES256_KEY_SIZE],
    const uint8_t iv[CRYPT_AES_BLOCK_SIZE],
    const uint8_t* in,
    uint8_t* out,
    size_t length
);

/**
 * @brief Decrypts with AES-256-CBC, without removing padding.
 *
 * Verify the authentication code of the message first.
 * See crypt_aes256_cbc_encrypt() for the parameters and the return values.
 */
error_t crypt_aes256_cbc_decrypt(
    const uint8_t key[CRYPT_AES256_KEY_SIZE],
    const uint8_t iv[CRYPT_AES_BLOCK_SIZE],
    const uint8_t* in,
    uint8_t* out,
    size_t length
);

#ifdef __cplusplus
}
#endif
