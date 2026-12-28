// SPDX-License-Identifier: Apache-2.0
#include <crypt/crypt.h>

#include <tactility/MutexGuard.hpp>
#include <tactility/OwnedMutex.hpp>
#include <tactility/check.h>
#include <tactility/log.h>

#ifdef ESP_PLATFORM
#include <aes/esp_aes.h>
#else
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include <mbedtls/private/aes.h>
#endif
#include <psa/crypto.h>
#include <mbedtls/platform_util.h>
#include <cstring>
#include <cstdint>

#ifdef ESP_PLATFORM
#include "esp_mac.h"
#include "esp_random.h"
#include "nvs_flash.h"
#else
#include <random>
#endif

constexpr auto* TAG = "crypt";

#define TT_NVS_NAMESPACE "tt_secure"

constexpr int AES_MODE_ENCRYPT = 1;
constexpr int AES_MODE_DECRYPT = 0;

/**
 * Fills a buffer with cryptographically secure random bytes.
 * @param[out] out output buffer
 * @param[in] length number of bytes to fill
 */
static void fill_random(uint8_t* out, size_t length) {
#ifdef ESP_PLATFORM
    esp_fill_random(out, length);
#else
    static std::random_device rd;
    static std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(0, 255);
    for (size_t i = 0; i < length; ++i) {
        out[i] = static_cast<uint8_t>(dist(gen));
    }
#endif
}

#ifdef ESP_PLATFORM
/**
 * Get a key based on hardware parameters.
 * @param[out] key the output key
 */
static void get_hardware_key(uint8_t key[32]) {
    uint8_t mac[8];
    // MAC can be 6 or 8 bytes
    size_t mac_length = esp_mac_addr_len_get(ESP_MAC_EFUSE_FACTORY);
    LOG_I(TAG, "Using MAC with length %zu", mac_length);
    check(mac_length <= 8);
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY));

    // Fill buffer with repeating MAC
    for (size_t i = 0; i < 32; ++i) {
        key[i] = mac[i % mac_length];
    }
}
#endif

#ifdef ESP_PLATFORM
/**
 * The key is built up as follows:
 * - Fetch 32 bytes from NVS storage and store as key data
 * - Fetch 6-8 MAC bytes and overwrite the first 6-8 bytes of the key with this info
 *
 * When flash encryption is disabled:
 *   Without the MAC data, an attack would look like this:
 *   - Retrieve all the partitions from the ESP32
 *   - Read the key from NVS flash
 *   - Use the key to decrypt
 *   With the MAC data added, an attacker would have to do much more:
 *   - Retrieve all the partitions from the ESP32 (copy app)
 *   - Upload custom app to retrieve internal MAC
 *   - Read the key from NVS flash
 *   - Re-flash original app and combine it with the MAC
 *   - Use the key to decrypt
 *   - Re-flash the device with original firmware.
 *
 * Adding the MAC doesn't add a lot of extra security, but I think it's worth it.
 *
 * @param[out] key the output key
 * @return false when the key can't be read or stored. A new key is only made when there is none, as data that was
 * encrypted with the old one can't be decrypted anymore.
 */
static bool get_nvs_key(uint8_t key[32]) {
    // Two tasks must not both create the first key
    static tt::OwnedMutex mutex;
    tt::MutexGuard lock(mutex);

    nvs_handle_t handle;
    esp_err_t result = nvs_open(TT_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (result != ESP_OK) {
        LOG_E(TAG, "Failed to open NVS (%s)", esp_err_to_name(result));
        return false;
    }

    size_t length = 32;
    result = nvs_get_blob(handle, "key", key, &length);
    if (result == ESP_OK && length != 32) {
        result = ESP_ERR_NVS_INVALID_LENGTH;
    } else if (result == ESP_ERR_NVS_NOT_FOUND) {
        fill_random(key, 32);
        result = nvs_set_blob(handle, "key", key, 32);
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        if (result == ESP_OK) {
            LOG_I(TAG, "Stored new key in NVS");
        }
    }
    nvs_close(handle);

    if (result != ESP_OK) {
        LOG_E(TAG, "Failed to get key from NVS (%s)", esp_err_to_name(result));
        return false;
    }
    return true;
}
#endif

/**
 * Performs XOR on 2 memory regions and stores it in a third
 * @param[in] inLeft input buffer for XOR
 * @param[in] inRight second input buffer for XOR
 * @param[out] out output buffer for result of XOR
 * @param[in] length data length (all buffers must be at least this size)
 */
static void xorKey(const uint8_t* inLeft, const uint8_t* inRight, uint8_t* out, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        out[i] = inLeft[i] ^ inRight[i];
    }
}

/**
 * Combines a stored key and a hardware key into a single reliable key value.
 * @param[out] key the key output
 * @return false when the stored key isn't available
 */
static bool getKey(uint8_t key[32]) {
#if !defined(CONFIG_SECURE_BOOT) || !defined(CONFIG_SECURE_FLASH_ENC_ENABLED)
    LOG_W(TAG, "Using tt_secure_* code with secure boot and/or flash encryption disabled.");
    LOG_W(TAG, "An attacker with physical access to your ESP32 can decrypt your secure data.");
#endif

#ifdef ESP_PLATFORM
    uint8_t hardware_key[32];
    uint8_t nvs_key[32];

    get_hardware_key(hardware_key);
    const bool available = get_nvs_key(nvs_key);
    xorKey(hardware_key, nvs_key, key, 32);
    mbedtls_platform_zeroize(hardware_key, sizeof(hardware_key));
    mbedtls_platform_zeroize(nvs_key, sizeof(nvs_key));
    return available;
#else
    LOG_W(TAG, "Using unsafe key for debugging purposes.");
    memset(key, 0, 32);
    return true;
#endif
}

// psa_crypto_init() is safe to call more than once (subsequent calls are a cheap no-op); ESP-IDF
// calls it during startup already, but the simulator has no equivalent, so call it here too
// rather than depend on init order across callers.
static psa_status_t ensure_psa_crypto_init() {
    return psa_crypto_init();
}

void crypt_get_iv(const void* data, size_t dataLength, uint8_t iv[16]) {
    check(ensure_psa_crypto_init() == PSA_SUCCESS);
    uint8_t hash[32];
    size_t hash_length;
    check(psa_hash_compute(PSA_ALG_SHA_256, static_cast<const uint8_t*>(data),
        dataLength, hash, sizeof(hash), &hash_length) == PSA_SUCCESS);
    check(hash_length == sizeof(hash));
    memcpy(iv, hash, 16);
    mbedtls_platform_zeroize(hash, sizeof(hash));
}

void crypt_generate_iv(uint8_t iv[16]) {
    fill_random(iv, 16);
}

static int aes256CryptCbc(
    const uint8_t key[32],
    int mode,
    size_t length,
    unsigned char iv[16],
    const unsigned char* input,
    unsigned char* output
) {
    check(key && iv && input && output);

    if ((length % 16) || (length == 0)) {
        return -1; // TODO: Proper error code from mbed lib?
    }

#ifdef ESP_PLATFORM
    esp_aes_context master;
    esp_aes_init(&master);
    esp_aes_setkey(&master, key, 256);
    int result = esp_aes_crypt_cbc(&master, mode, length, iv, input, output);
    esp_aes_free(&master);
#else
    mbedtls_aes_context master;
    mbedtls_aes_init(&master);
    if (mode == AES_MODE_ENCRYPT) {
        mbedtls_aes_setkey_enc(&master, key, 256);
    } else {
        mbedtls_aes_setkey_dec(&master, key, 256);
    }
    int result = mbedtls_aes_crypt_cbc(&master, mode, length, iv, input, output);
    mbedtls_aes_free(&master);
#endif
    return result;
}

int crypt_encrypt(const uint8_t iv[16], const uint8_t* inData, uint8_t* outData, size_t dataLength) {
    uint8_t key[32];
    if (!getKey(key)) {
        return -1;
    }

    // TODO: Is this still needed after switching to regular AES functions?
    uint8_t iv_copy[16];
    memcpy(iv_copy, iv, sizeof(iv_copy));

    int result = aes256CryptCbc(key, AES_MODE_ENCRYPT, dataLength, iv_copy, inData, outData);
    mbedtls_platform_zeroize(key, sizeof(key));
    mbedtls_platform_zeroize(iv_copy, sizeof(iv_copy));
    return result;
}

int crypt_decrypt(const uint8_t iv[16], const uint8_t* inData, uint8_t* outData, size_t dataLength) {
    uint8_t key[32];
    if (!getKey(key)) {
        return -1;
    }

    // TODO: Is this still needed after switching to regular AES functions?
    uint8_t iv_copy[16];
    memcpy(iv_copy, iv, sizeof(iv_copy));

    int result = aes256CryptCbc(key, AES_MODE_DECRYPT, dataLength, iv_copy, inData, outData);
    mbedtls_platform_zeroize(key, sizeof(key));
    mbedtls_platform_zeroize(iv_copy, sizeof(iv_copy));
    return result;
}
