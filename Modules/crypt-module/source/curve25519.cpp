// SPDX-License-Identifier: Apache-2.0
#include <crypt/curve25519.h>

#include <ed_25519.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>

#include <cstdint>
#include <cstring>

extern "C" {
#include <ge.h>
}

namespace {

/** The order of the base point, little endian */
constexpr uint8_t GROUP_ORDER[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10
};

bool is_below_group_order(const uint8_t scalar[32]) {
    for (int i = 31; i >= 0; i--) {
        if (scalar[i] != GROUP_ORDER[i]) {
            return scalar[i] < GROUP_ORDER[i];
        }
    }
    return false;
}

/** Anyone can make a signature for a key of low order. Such a key multiplied by 8 is the identity point, which has x = 0. */
bool is_low_order(const uint8_t publicKey[32]) {
    ge_p3 point;
    if (ge_frombytes_negate_vartime(&point, publicKey) != 0) {
        return false;
    }
    ge_p2 multiple;
    ge_p3_to_p2(&multiple, &point);
    for (int i = 0; i < 3; i++) {
        ge_p1p1 doubled;
        ge_p2_dbl(&doubled, &multiple);
        ge_p1p1_to_p2(&multiple, &doubled);
    }
    return fe_isnonzero(multiple.X) == 0;
}

struct ExpandedKey {
    uint8_t publicKey[32];
    uint8_t privateKey[64];

    explicit ExpandedKey(const uint8_t seed[32]) { ed25519_create_keypair(publicKey, privateKey, seed); }
    ~ExpandedKey() { mbedtls_platform_zeroize(privateKey, sizeof(privateKey)); }
};

psa_key_id_t import_x25519_key(const uint8_t* privateKey) {
    if (psa_crypto_init() != PSA_SUCCESS) {
        return PSA_KEY_ID_NULL;
    }
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDH);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    return psa_import_key(&attributes, privateKey, CRYPT_X25519_KEY_SIZE, &id) == PSA_SUCCESS ? id : PSA_KEY_ID_NULL;
}

} // namespace

extern "C" {

void crypt_ed25519_get_public_key(const uint8_t private_key[CRYPT_ED25519_KEY_SIZE], uint8_t public_key[CRYPT_ED25519_KEY_SIZE]) {
    const ExpandedKey key(private_key);
    memcpy(public_key, key.publicKey, sizeof(key.publicKey));
}

void crypt_ed25519_sign(
    const uint8_t private_key[CRYPT_ED25519_KEY_SIZE],
    const void* message,
    size_t length,
    uint8_t signature[CRYPT_ED25519_SIGNATURE_SIZE]
) {
    const ExpandedKey key(private_key);
    ed25519_sign(signature, static_cast<const uint8_t*>(message), length, key.publicKey, key.privateKey);
}

bool crypt_ed25519_verify(
    const uint8_t public_key[CRYPT_ED25519_KEY_SIZE],
    const void* message,
    size_t length,
    const uint8_t signature[CRYPT_ED25519_SIGNATURE_SIZE]
) {
    return is_below_group_order(signature + 32) && !is_low_order(public_key) &&
        ed25519_verify(signature, static_cast<const uint8_t*>(message), length, public_key) == 1;
}

error_t crypt_x25519_get_public_key(const uint8_t private_key[CRYPT_X25519_KEY_SIZE], uint8_t public_key[CRYPT_X25519_KEY_SIZE]) {
    const psa_key_id_t id = import_x25519_key(private_key);
    if (id == PSA_KEY_ID_NULL) {
        return ERROR_RESOURCE;
    }
    size_t length = 0;
    const bool success = psa_export_public_key(id, public_key, CRYPT_X25519_KEY_SIZE, &length) == PSA_SUCCESS &&
        length == CRYPT_X25519_KEY_SIZE;
    psa_destroy_key(id);
    return success ? ERROR_NONE : ERROR_RESOURCE;
}

error_t crypt_x25519_exchange(
    const uint8_t private_key[CRYPT_X25519_KEY_SIZE],
    const uint8_t peer_public_key[CRYPT_X25519_KEY_SIZE],
    uint8_t shared_secret[CRYPT_X25519_KEY_SIZE]
) {
    const psa_key_id_t id = import_x25519_key(private_key);
    if (id == PSA_KEY_ID_NULL) {
        return ERROR_RESOURCE;
    }
    size_t length = 0;
    const psa_status_t status = psa_raw_key_agreement(
        PSA_ALG_ECDH, id, peer_public_key, CRYPT_X25519_KEY_SIZE, shared_secret, CRYPT_X25519_KEY_SIZE, &length
    );
    psa_destroy_key(id);
    if (status == PSA_ERROR_INVALID_ARGUMENT) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (status != PSA_SUCCESS || length != CRYPT_X25519_KEY_SIZE) {
        return ERROR_RESOURCE;
    }
    uint8_t combined = 0;
    for (size_t i = 0; i < CRYPT_X25519_KEY_SIZE; i++) {
        combined = static_cast<uint8_t>(combined | shared_secret[i]);
    }
    return combined != 0 ? ERROR_NONE : ERROR_INVALID_ARGUMENT;
}

}
