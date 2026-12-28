// SPDX-License-Identifier: Apache-2.0
#include <crypt/primitives.h>

#include <mbedtls/platform_util.h>
#include <psa/crypto.h>

#include <algorithm>
#include <cstring>

namespace {

constexpr auto HMAC_ALGORITHM = PSA_ALG_HMAC(PSA_ALG_SHA_256);

psa_key_id_t import_key(psa_key_type_t type, psa_algorithm_t algorithm, psa_key_usage_t usage, const uint8_t* key, size_t length) {
    if (psa_crypto_init() != PSA_SUCCESS) {
        return PSA_KEY_ID_NULL;
    }
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, type);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_set_key_usage_flags(&attributes, usage);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    return psa_import_key(&attributes, key, length, &id) == PSA_SUCCESS ? id : PSA_KEY_ID_NULL;
}

struct Part {
    const void* data;
    size_t length;
};

error_t hmac(const uint8_t* key, size_t keyLength, const Part* parts, size_t partCount, uint8_t mac[CRYPT_SHA256_SIZE]) {
    const psa_key_id_t id = import_key(PSA_KEY_TYPE_HMAC, HMAC_ALGORITHM, PSA_KEY_USAGE_SIGN_MESSAGE, key, keyLength);
    if (id == PSA_KEY_ID_NULL) {
        return ERROR_RESOURCE;
    }
    psa_mac_operation_t operation = PSA_MAC_OPERATION_INIT;
    bool success = psa_mac_sign_setup(&operation, id, HMAC_ALGORITHM) == PSA_SUCCESS;
    for (size_t i = 0; i < partCount && success; i++) {
        success = parts[i].length == 0 ||
            psa_mac_update(&operation, static_cast<const uint8_t*>(parts[i].data), parts[i].length) == PSA_SUCCESS;
    }
    size_t length = 0;
    success = success && psa_mac_sign_finish(&operation, mac, CRYPT_SHA256_SIZE, &length) == PSA_SUCCESS &&
        length == CRYPT_SHA256_SIZE;
    psa_mac_abort(&operation);
    psa_destroy_key(id);
    return success ? ERROR_NONE : ERROR_RESOURCE;
}

error_t aes256_cbc(bool encrypt, const uint8_t* key, const uint8_t* iv, const uint8_t* in, uint8_t* out, size_t length) {
    if (length == 0 || length % CRYPT_AES_BLOCK_SIZE != 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    const psa_key_id_t id = import_key(
        PSA_KEY_TYPE_AES, PSA_ALG_CBC_NO_PADDING, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT,
        key, CRYPT_AES256_KEY_SIZE
    );
    if (id == PSA_KEY_ID_NULL) {
        return ERROR_RESOURCE;
    }
    psa_cipher_operation_t operation = PSA_CIPHER_OPERATION_INIT;
    const psa_status_t setup = encrypt
        ? psa_cipher_encrypt_setup(&operation, id, PSA_ALG_CBC_NO_PADDING)
        : psa_cipher_decrypt_setup(&operation, id, PSA_ALG_CBC_NO_PADDING);
    size_t updated = 0;
    size_t finished = 0;
    const bool success = setup == PSA_SUCCESS &&
        psa_cipher_set_iv(&operation, iv, CRYPT_AES_BLOCK_SIZE) == PSA_SUCCESS &&
        psa_cipher_update(&operation, in, length, out, length, &updated) == PSA_SUCCESS &&
        psa_cipher_finish(&operation, out + updated, length - updated, &finished) == PSA_SUCCESS &&
        updated + finished == length;
    psa_cipher_abort(&operation);
    psa_destroy_key(id);
    return success ? ERROR_NONE : ERROR_RESOURCE;
}

} // namespace

extern "C" {

error_t crypt_random(void* out, size_t length) {
    if (length == 0) {
        return ERROR_NONE;
    }
    const bool success = psa_crypto_init() == PSA_SUCCESS &&
        psa_generate_random(static_cast<uint8_t*>(out), length) == PSA_SUCCESS;
    return success ? ERROR_NONE : ERROR_RESOURCE;
}

bool crypt_equal(const void* left, const void* right, size_t length) {
    const auto* leftBytes = static_cast<const volatile uint8_t*>(left);
    const auto* rightBytes = static_cast<const volatile uint8_t*>(right);
    uint8_t difference = 0;
    for (size_t i = 0; i < length; i++) {
        difference = static_cast<uint8_t>(difference | (leftBytes[i] ^ rightBytes[i]));
    }
    return difference == 0;
}

error_t crypt_sha256(const void* data, size_t length, uint8_t hash[CRYPT_SHA256_SIZE]) {
    size_t hashLength = 0;
    const bool success = psa_crypto_init() == PSA_SUCCESS &&
        psa_hash_compute(PSA_ALG_SHA_256, static_cast<const uint8_t*>(data), length, hash, CRYPT_SHA256_SIZE, &hashLength) == PSA_SUCCESS &&
        hashLength == CRYPT_SHA256_SIZE;
    return success ? ERROR_NONE : ERROR_RESOURCE;
}

error_t crypt_hmac_sha256(const uint8_t* key, size_t key_length, const void* data, size_t length, uint8_t mac[CRYPT_SHA256_SIZE]) {
    if (key_length == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    const Part part = {data, length};
    return hmac(key, key_length, &part, 1, mac);
}

error_t crypt_hkdf_sha256(
    const uint8_t* secret, size_t secret_length,
    const uint8_t* salt, size_t salt_length,
    const uint8_t* info, size_t info_length,
    uint8_t* out, size_t out_length
) {
    if (out_length == 0 || out_length > CRYPT_HKDF_SHA256_MAX_SIZE) {
        return ERROR_INVALID_ARGUMENT;
    }

    const uint8_t emptySalt[CRYPT_SHA256_SIZE] = {};
    const Part secretPart = {secret, secret_length};
    uint8_t pseudoRandomKey[CRYPT_SHA256_SIZE];
    error_t error = salt_length == 0
        ? hmac(emptySalt, sizeof(emptySalt), &secretPart, 1, pseudoRandomKey)
        : hmac(salt, salt_length, &secretPart, 1, pseudoRandomKey);

    uint8_t block[CRYPT_SHA256_SIZE];
    size_t blockLength = 0;
    uint8_t counter = 0;
    for (size_t offset = 0; offset < out_length && error == ERROR_NONE; offset += CRYPT_SHA256_SIZE) {
        counter++;
        const Part parts[] = {{block, blockLength}, {info, info_length}, {&counter, 1}};
        error = hmac(pseudoRandomKey, sizeof(pseudoRandomKey), parts, 3, block);
        if (error == ERROR_NONE) {
            blockLength = sizeof(block);
            memcpy(out + offset, block, std::min(out_length - offset, sizeof(block)));
        }
    }
    mbedtls_platform_zeroize(pseudoRandomKey, sizeof(pseudoRandomKey));
    mbedtls_platform_zeroize(block, sizeof(block));
    return error;
}

error_t crypt_aes256_cbc_encrypt(
    const uint8_t key[CRYPT_AES256_KEY_SIZE],
    const uint8_t iv[CRYPT_AES_BLOCK_SIZE],
    const uint8_t* in,
    uint8_t* out,
    size_t length
) {
    return aes256_cbc(true, key, iv, in, out, length);
}

error_t crypt_aes256_cbc_decrypt(
    const uint8_t key[CRYPT_AES256_KEY_SIZE],
    const uint8_t iv[CRYPT_AES_BLOCK_SIZE],
    const uint8_t* in,
    uint8_t* out,
    size_t length
) {
    return aes256_cbc(false, key, iv, in, out, length);
}

}
