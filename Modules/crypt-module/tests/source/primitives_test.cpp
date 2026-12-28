// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "hex.h"

#include <crypt/primitives.h>

#include <cstring>

using Bytes = std::vector<uint8_t>;

static Bytes hmacOf(const Bytes& key, const Bytes& data) {
    Bytes mac(CRYPT_SHA256_SIZE);
    REQUIRE_EQ(crypt_hmac_sha256(key.data(), key.size(), data.data(), data.size(), mac.data()), ERROR_NONE);
    return mac;
}

static Bytes hkdfOf(const Bytes& secret, const Bytes& salt, const Bytes& info, size_t length) {
    Bytes out(length);
    REQUIRE_EQ(crypt_hkdf_sha256(secret.data(), secret.size(), salt.data(), salt.size(), info.data(), info.size(), out.data(), length), ERROR_NONE);
    return out;
}

TEST_CASE("crypt_sha256 matches the FIPS 180 examples") {
    Bytes hash(CRYPT_SHA256_SIZE);
    CHECK_EQ(crypt_sha256("abc", 3, hash.data()), ERROR_NONE);
    CHECK_EQ(hash, fromHex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(crypt_sha256(nullptr, 0, hash.data()), ERROR_NONE);
    CHECK_EQ(hash, fromHex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
}

TEST_CASE("crypt_hmac_sha256 matches RFC 4231") {
    const char* hiThere = "Hi There";
    CHECK_EQ(hmacOf(Bytes(20, 0x0b), Bytes(hiThere, hiThere + 8)), fromHex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    const char* largeKey = "Test Using Larger Than Block-Size Key - Hash Key First";
    CHECK_EQ(hmacOf(Bytes(131, 0xaa), Bytes(largeKey, largeKey + strlen(largeKey))), fromHex("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
}

TEST_CASE("crypt_hmac_sha256 rejects an empty key") {
    uint8_t mac[CRYPT_SHA256_SIZE];
    CHECK_EQ(crypt_hmac_sha256(nullptr, 0, "a", 1, mac), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("crypt_hkdf_sha256 matches RFC 5869") {
    CHECK_EQ(
        hkdfOf(Bytes(22, 0x0b), fromHex("000102030405060708090a0b0c"), fromHex("f0f1f2f3f4f5f6f7f8f9"), 42),
        fromHex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865")
    );
    CHECK_EQ(
        hkdfOf(Bytes(22, 0x0b), {}, {}, 42),
        fromHex("8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8")
    );
}

TEST_CASE("crypt_hkdf_sha256 checks the output length") {
    const uint8_t secret[1] = {1};
    Bytes out(CRYPT_HKDF_SHA256_MAX_SIZE + 1);
    CHECK_EQ(crypt_hkdf_sha256(secret, 1, nullptr, 0, nullptr, 0, out.data(), 0), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(crypt_hkdf_sha256(secret, 1, nullptr, 0, nullptr, 0, out.data(), out.size()), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(crypt_hkdf_sha256(secret, 1, nullptr, 0, nullptr, 0, out.data(), CRYPT_HKDF_SHA256_MAX_SIZE), ERROR_NONE);
}

TEST_CASE("AES-256-CBC matches NIST SP 800-38A") {
    const Bytes key = fromHex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
    const Bytes iv = fromHex("000102030405060708090a0b0c0d0e0f");
    const Bytes plain = fromHex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    const Bytes encrypted = fromHex("f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d");
    Bytes out(plain.size());
    CHECK_EQ(crypt_aes256_cbc_encrypt(key.data(), iv.data(), plain.data(), out.data(), plain.size()), ERROR_NONE);
    CHECK_EQ(out, encrypted);
    CHECK_EQ(crypt_aes256_cbc_decrypt(key.data(), iv.data(), encrypted.data(), out.data(), encrypted.size()), ERROR_NONE);
    CHECK_EQ(out, plain);
}

TEST_CASE("AES-256-CBC rejects a length that isn't a multiple of 16") {
    const uint8_t key[CRYPT_AES256_KEY_SIZE] = {};
    const uint8_t iv[CRYPT_AES_BLOCK_SIZE] = {};
    const uint8_t in[32] = {};
    uint8_t out[32];
    for (const size_t length : {0, 15, 17}) {
        CHECK_EQ(crypt_aes256_cbc_encrypt(key, iv, in, out, length), ERROR_INVALID_ARGUMENT);
        CHECK_EQ(crypt_aes256_cbc_decrypt(key, iv, in, out, length), ERROR_INVALID_ARGUMENT);
    }
}

TEST_CASE("crypt_equal compares every byte") {
    const uint8_t left[4] = {1, 2, 3, 4};
    uint8_t right[4] = {1, 2, 3, 4};
    CHECK(crypt_equal(left, right, sizeof(left)));
    for (auto& byte : right) {
        byte ^= 0x80;
        CHECK_FALSE(crypt_equal(left, right, sizeof(left)));
        byte ^= 0x80;
    }
    CHECK(crypt_equal(nullptr, nullptr, 0));
}

TEST_CASE("crypt_random gives different output every time") {
    uint8_t first[32] = {};
    uint8_t second[32] = {};
    CHECK_EQ(crypt_random(first, sizeof(first)), ERROR_NONE);
    CHECK_EQ(crypt_random(second, sizeof(second)), ERROR_NONE);
    CHECK_NE(memcmp(first, second, sizeof(first)), 0);
    CHECK_EQ(crypt_random(nullptr, 0), ERROR_NONE);
}
