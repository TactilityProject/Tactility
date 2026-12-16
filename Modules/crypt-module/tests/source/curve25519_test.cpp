// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "hex.h"

#include <crypt/curve25519.h>

using Bytes = std::vector<uint8_t>;

struct SignatureVector {
    const char* privateKey;
    const char* publicKey;
    const char* message;
    const char* signature;
};

// RFC 8032 section 7.1, tests 1 to 3
static const SignatureVector SIGNATURES[] = {
    {
        "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
        "",
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"
    },
    {
        "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
        "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
        "72",
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"
    },
    {
        "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
        "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
        "af82",
        "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"
    }
};

TEST_CASE("Ed25519 matches RFC 8032") {
    for (const auto& vector : SIGNATURES) {
        const Bytes privateKey = fromHex(vector.privateKey);
        const Bytes message = fromHex(vector.message);
        Bytes publicKey(CRYPT_ED25519_KEY_SIZE);
        crypt_ed25519_get_public_key(privateKey.data(), publicKey.data());
        CHECK_EQ(publicKey, fromHex(vector.publicKey));
        Bytes signature(CRYPT_ED25519_SIGNATURE_SIZE);
        crypt_ed25519_sign(privateKey.data(), message.data(), message.size(), signature.data());
        CHECK_EQ(signature, fromHex(vector.signature));
        CHECK(crypt_ed25519_verify(publicKey.data(), message.data(), message.size(), signature.data()));
    }
}

TEST_CASE("crypt_ed25519_verify rejects any changed bit") {
    const Bytes publicKey = fromHex(SIGNATURES[2].publicKey);
    const Bytes message = fromHex(SIGNATURES[2].message);
    Bytes signature = fromHex(SIGNATURES[2].signature);
    for (size_t bit = 0; bit < signature.size() * 8; bit++) {
        signature[bit / 8] ^= 1 << (bit % 8);
        CHECK_FALSE(crypt_ed25519_verify(publicKey.data(), message.data(), message.size(), signature.data()));
        signature[bit / 8] ^= 1 << (bit % 8);
    }
    CHECK_FALSE(crypt_ed25519_verify(publicKey.data(), message.data(), message.size() - 1, signature.data()));
    CHECK_FALSE(crypt_ed25519_verify(fromHex(SIGNATURES[1].publicKey).data(), message.data(), message.size(), signature.data()));
}

TEST_CASE("crypt_ed25519_verify rejects a signature with the group order added to S") {
    const Bytes order = fromHex("edd3f55c1a631258d69cf7a2def9de1400000000000000000000000000000010");
    const Bytes publicKey = fromHex(SIGNATURES[0].publicKey);
    Bytes signature = fromHex(SIGNATURES[0].signature);
    int carry = 0;
    for (size_t i = 0; i < order.size(); i++) {
        carry += signature[32 + i] + order[i];
        signature[32 + i] = static_cast<uint8_t>(carry);
        carry >>= 8;
    }
    CHECK_FALSE(crypt_ed25519_verify(publicKey.data(), nullptr, 0, signature.data()));
}

TEST_CASE("crypt_ed25519_verify rejects public keys of low order") {
    // R is the identity point and S is 0
    Bytes signature(CRYPT_ED25519_SIGNATURE_SIZE);
    signature[0] = 1;
    for (const char* key : {
        "0000000000000000000000000000000000000000000000000000000000000000",
        "0100000000000000000000000000000000000000000000000000000000000000",
        "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
        "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a"
    }) {
        Bytes publicKey = fromHex(key);
        for (const uint8_t sign : { 0x00, 0x80 }) {
            publicKey[31] = static_cast<uint8_t>((publicKey[31] & 0x7f) | sign);
            // A key of order 8 accepts this signature for about 1 in 8 messages
            int accepted = 0;
            for (int i = 0; i < 256; i++) {
                const uint8_t message = static_cast<uint8_t>(i);
                accepted += crypt_ed25519_verify(publicKey.data(), &message, 1, signature.data());
            }
            CAPTURE(key);
            CAPTURE(sign);
            CHECK_EQ(accepted, 0);
        }
    }
}

TEST_CASE("X25519 matches RFC 7748") {
    const Bytes alicePrivate = fromHex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    const Bytes bobPrivate = fromHex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    Bytes alicePublic(CRYPT_X25519_KEY_SIZE);
    Bytes bobPublic(CRYPT_X25519_KEY_SIZE);
    CHECK_EQ(crypt_x25519_get_public_key(alicePrivate.data(), alicePublic.data()), ERROR_NONE);
    CHECK_EQ(crypt_x25519_get_public_key(bobPrivate.data(), bobPublic.data()), ERROR_NONE);
    CHECK_EQ(alicePublic, fromHex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"));
    CHECK_EQ(bobPublic, fromHex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"));

    const Bytes expected = fromHex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    Bytes secret(CRYPT_X25519_KEY_SIZE);
    CHECK_EQ(crypt_x25519_exchange(alicePrivate.data(), bobPublic.data(), secret.data()), ERROR_NONE);
    CHECK_EQ(secret, expected);
    CHECK_EQ(crypt_x25519_exchange(bobPrivate.data(), alicePublic.data(), secret.data()), ERROR_NONE);
    CHECK_EQ(secret, expected);
}

TEST_CASE("crypt_x25519_exchange rejects public keys of low order") {
    const Bytes privateKey = fromHex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    Bytes secret(CRYPT_X25519_KEY_SIZE);
    for (const char* key : {
        "0000000000000000000000000000000000000000000000000000000000000000",
        "0100000000000000000000000000000000000000000000000000000000000000",
        "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800"
    }) {
        CHECK_EQ(crypt_x25519_exchange(privateKey.data(), fromHex(key).data(), secret.data()), ERROR_INVALID_ARGUMENT);
    }
}
