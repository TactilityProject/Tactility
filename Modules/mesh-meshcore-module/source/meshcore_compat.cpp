// SPDX-License-Identifier: Apache-2.0
#include <AES.h>
#include <Ed25519.h>
#include <SHA256.h>

#include <ed_25519.h>

#include <tactility/check.h>

#include <algorithm>
#include <cstring>

// region AES128

void AES128::clear() {
    psa_destroy_key(encryptKey);
    psa_destroy_key(decryptKey);
    encryptKey = PSA_KEY_ID_NULL;
    decryptKey = PSA_KEY_ID_NULL;
}

namespace {

psa_key_id_t importAesKey(const uint8_t* key, size_t length, psa_key_usage_t usage) {
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
    psa_set_key_usage_flags(&attributes, usage);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    return (psa_import_key(&attributes, key, length, &id) == PSA_SUCCESS) ? id : PSA_KEY_ID_NULL;
}

/** A block that can't be processed becomes zeros, which fails the MAC or the parsing of the receiver */
void processBlock(psa_key_id_t key, bool encrypt, uint8_t* output, const uint8_t* input) {
    uint8_t result[16] = {};
    size_t length = 0;
    const psa_status_t status = encrypt
        ? psa_cipher_encrypt(key, PSA_ALG_ECB_NO_PADDING, input, 16, result, sizeof(result), &length)
        : psa_cipher_decrypt(key, PSA_ALG_ECB_NO_PADDING, input, 16, result, sizeof(result), &length);
    if (status != PSA_SUCCESS || length != 16) {
        memset(result, 0, sizeof(result));
    }
    memcpy(output, result, sizeof(result));
}

} // namespace

bool AES128::setKey(const uint8_t* key, size_t length) {
    clear();
    psa_crypto_init();
    encryptKey = importAesKey(key, length, PSA_KEY_USAGE_ENCRYPT);
    decryptKey = importAesKey(key, length, PSA_KEY_USAGE_DECRYPT);
    // The library ignores the result, so it would send a frame without valid ciphertext
    check(encryptKey != PSA_KEY_ID_NULL && decryptKey != PSA_KEY_ID_NULL);
    return true;
}

void AES128::encryptBlock(uint8_t* output, const uint8_t* input) {
    processBlock(encryptKey, true, output, input);
}

void AES128::decryptBlock(uint8_t* output, const uint8_t* input) {
    processBlock(decryptKey, false, output, input);
}

// endregion

// region SHA256

SHA256::SHA256() {
    reset();
}

void SHA256::clear() {
    psa_hash_abort(&hash);
    psa_mac_abort(&mac);
    psa_destroy_key(macKey);
    macKey = PSA_KEY_ID_NULL;
    hmac = false;
}

void SHA256::reset() {
    clear();
    psa_crypto_init();
    psa_hash_setup(&hash, PSA_ALG_SHA_256);
}

void SHA256::update(const void* data, size_t length) {
    if (hmac) {
        psa_mac_update(&mac, static_cast<const uint8_t*>(data), length);
    } else {
        psa_hash_update(&hash, static_cast<const uint8_t*>(data), length);
    }
}

void SHA256::finalize(void* output, size_t length) {
    uint8_t full[32] = {};
    size_t fullLength = 0;
    psa_hash_finish(&hash, full, sizeof(full), &fullLength);
    memcpy(output, full, std::min(length, sizeof(full)));
}

void SHA256::resetHMAC(const void* key, size_t keyLength) {
    clear();
    psa_crypto_init();
    const auto algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    if (psa_import_key(&attributes, static_cast<const uint8_t*>(key), keyLength, &macKey) == PSA_SUCCESS) {
        psa_mac_sign_setup(&mac, macKey, algorithm);
    }
    hmac = true;
}

void SHA256::finalizeHMAC(const void*, size_t, void* output, size_t length) {
    // A MAC that couldn't be computed is all zeros, which doesn't match a valid one
    uint8_t full[32] = {};
    size_t fullLength = 0;
    if (psa_mac_sign_finish(&mac, full, sizeof(full), &fullLength) != PSA_SUCCESS) {
        memset(full, 0, sizeof(full));
    }
    memcpy(output, full, std::min(length, sizeof(full)));
}

// endregion

bool Ed25519::verify(const uint8_t signature[64], const uint8_t publicKey[32], const void* message, size_t length) {
    return ed25519_verify(signature, static_cast<const unsigned char*>(message), length, publicKey) == 1;
}
