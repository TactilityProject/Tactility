// SPDX-License-Identifier: Apache-2.0
#include <mesh_meshcore/meshcore_crypto.h>

#include <psa/crypto.h>

#include <cstring>

#ifdef ESP_PLATFORM
#include <esp_random.h>
#else
#include <random>
#endif

namespace {

psa_key_id_t importKey(psa_key_type_t type, psa_algorithm_t algorithm, psa_key_usage_t usage, const uint8_t* key, size_t length) {
    psa_crypto_init();
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, type);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_set_key_usage_flags(&attributes, usage);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    if (psa_import_key(&attributes, key, length, &id) != PSA_SUCCESS) {
        return PSA_KEY_ID_NULL;
    }
    return id;
}

} // namespace

bool meshcore_hmac_sha256(const uint8_t* secret, size_t secret_length, const uint8_t* data, size_t length, uint8_t mac[32]) {
    const auto algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    const psa_key_id_t key = importKey(PSA_KEY_TYPE_HMAC, algorithm, PSA_KEY_USAGE_SIGN_MESSAGE, secret, secret_length);
    size_t macLength = 0;
    const bool ok = key != PSA_KEY_ID_NULL && psa_mac_compute(key, algorithm, data, length, mac, 32, &macLength) == PSA_SUCCESS;
    if (!ok) {
        memset(mac, 0, 32);
    }
    psa_destroy_key(key);
    return ok;
}

void meshcore_sha256(uint8_t* hash, size_t hash_size, const uint8_t* data, size_t length) {
    psa_crypto_init();
    uint8_t full[32] = {};
    size_t fullLength = 0;
    psa_hash_compute(PSA_ALG_SHA_256, data, length, full, sizeof(full), &fullLength);
    memcpy(hash, full, hash_size < sizeof(full) ? hash_size : sizeof(full));
}

void meshcore_random(uint8_t* buffer, size_t length) {
#ifdef ESP_PLATFORM
    esp_fill_random(buffer, length);
#else
    std::random_device device;
    for (size_t i = 0; i < length; i++) {
        buffer[i] = static_cast<uint8_t>(device());
    }
#endif
}
