// SPDX-License-Identifier: GPL-3.0-only
#include <mesh_meshtastic/meshtastic_protocol.h>

#include <pb_decode.h>
#include <pb_encode.h>
#include <psa/crypto.h>

#include <cstdio>
#include <cstring>

namespace {

/** Bit 1 of Data.bitfield mirrors want_response */
constexpr uint8_t BITFIELD_WANT_RESPONSE = 1 << 1;

} // namespace

const uint8_t MESHTASTIC_DEFAULT_KEY[16] = {
    0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59, 0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01
};

bool meshtastic_expand_psk(const uint8_t* psk, size_t length, MeshtasticChannelKey* key) {
    if (length == 1) {
        if (psk[0] == 0 || psk[0] > 10) {
            return false;
        }
        memcpy(key->bytes, MESHTASTIC_DEFAULT_KEY, 16);
        key->bytes[15] = (uint8_t)(key->bytes[15] + psk[0] - 1);
        key->length = 16;
        return true;
    }
    if (length == 16 || length == 32) {
        memcpy(key->bytes, psk, length);
        key->length = (uint8_t)length;
        return true;
    }
    return false;
}

uint8_t meshtastic_channel_hash(const char* name, const MeshtasticChannelKey& key) {
    uint8_t hash = 0;
    for (const char* c = name; *c != '\0'; c++) {
        hash ^= (uint8_t)*c;
    }
    for (size_t i = 0; i < key.length; i++) {
        hash ^= key.bytes[i];
    }
    return hash;
}

int32_t meshtastic_channel_frequency(const char* name, int32_t bandStart, int32_t bandEnd, int32_t bandwidth) {
    uint32_t hash = 5381;
    for (const char* c = name; *c != '\0'; c++) {
        hash = (hash << 5) + hash + (uint8_t)*c;
    }
    // Match Meshtastic 2.8 by rounding the band span to the nearest slot count.
    const int32_t channelCount = (bandEnd - bandStart + bandwidth / 2) / bandwidth;
    const int32_t slot = (channelCount > 0) ? (int32_t)(hash % (uint32_t)channelCount) : 0;
    return bandStart + bandwidth / 2 + slot * bandwidth;
}

void meshtastic_write_header(const MeshtasticHeader& header, uint8_t data[MESHTASTIC_HEADER_SIZE]) {
    const uint32_t words[3] = { header.to, header.from, header.id };
    for (int word = 0; word < 3; word++) {
        for (int i = 0; i < 4; i++) {
            data[word * 4 + i] = (uint8_t)(words[word] >> (8 * i));
        }
    }
    data[12] = (uint8_t)((header.hopLimit & 0x07) | (header.wantAck ? 0x08 : 0) | (header.viaMqtt ? 0x10 : 0) | ((header.hopStart & 0x07) << 5));
    data[13] = header.channelHash;
    data[14] = header.nextHop;
    data[15] = header.relayNode;
}

bool meshtastic_read_header(const uint8_t* data, size_t length, MeshtasticHeader* header) {
    if (length < MESHTASTIC_HEADER_SIZE) {
        return false;
    }
    auto readU32 = [data](int offset) {
        return data[offset] | (data[offset + 1] << 8) | (data[offset + 2] << 16) | ((uint32_t)data[offset + 3] << 24);
    };
    header->to = readU32(0);
    header->from = readU32(4);
    header->id = readU32(8);
    header->hopLimit = data[12] & 0x07;
    header->wantAck = (data[12] & 0x08) != 0;
    header->viaMqtt = (data[12] & 0x10) != 0;
    header->hopStart = (data[12] >> 5) & 0x07;
    header->channelHash = data[13];
    header->nextHop = data[14];
    header->relayNode = data[15];
    return true;
}

bool meshtastic_crypt(const MeshtasticChannelKey& key, uint32_t packetId, uint32_t from, const uint8_t* input, uint8_t* output, size_t length) {
    // Nonce: packet id as 64-bit little-endian, sender as 32-bit little-endian, then a zero block counter
    uint8_t nonce[16] = {};
    for (int i = 0; i < 4; i++) {
        nonce[i] = (uint8_t)(packetId >> (8 * i));
        nonce[8 + i] = (uint8_t)(from >> (8 * i));
    }

    psa_crypto_init();
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_algorithm(&attributes, PSA_ALG_CTR);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    if (psa_import_key(&attributes, key.bytes, key.length, &id) != PSA_SUCCESS) {
        return false;
    }

    psa_cipher_operation_t operation = PSA_CIPHER_OPERATION_INIT;
    size_t written = 0;
    size_t finished = 0;
    const bool ok = psa_cipher_encrypt_setup(&operation, id, PSA_ALG_CTR) == PSA_SUCCESS &&
        psa_cipher_set_iv(&operation, nonce, sizeof(nonce)) == PSA_SUCCESS &&
        psa_cipher_update(&operation, input, length, output, length, &written) == PSA_SUCCESS &&
        psa_cipher_finish(&operation, output + written, length - written, &finished) == PSA_SUCCESS;
    psa_cipher_abort(&operation);
    psa_destroy_key(id);
    return ok && written + finished == length;
}

namespace {

constexpr psa_algorithm_t PKI_AEAD_ALGORITHM = PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, 8);

psa_key_id_t importPrivateKey(const uint8_t privateKey[MESHTASTIC_PUBLIC_KEY_SIZE]) {
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&attributes, 255);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDH);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    if (psa_import_key(&attributes, privateKey, MESHTASTIC_PUBLIC_KEY_SIZE, &id) != PSA_SUCCESS) {
        return PSA_KEY_ID_NULL;
    }
    return id;
}

/** The AES-256 key: the SHA-256 of the X25519 shared secret, like Meshtastic derives it */
bool deriveSharedKey(const uint8_t privateKey[MESHTASTIC_PUBLIC_KEY_SIZE], const uint8_t peerPublicKey[MESHTASTIC_PUBLIC_KEY_SIZE], uint8_t sharedKey[32]) {
    psa_crypto_init();
    const psa_key_id_t id = importPrivateKey(privateKey);
    if (id == PSA_KEY_ID_NULL) {
        return false;
    }
    uint8_t secret[32];
    size_t secretLength = 0;
    bool ok = psa_raw_key_agreement(PSA_ALG_ECDH, id, peerPublicKey, MESHTASTIC_PUBLIC_KEY_SIZE, secret, sizeof(secret), &secretLength) == PSA_SUCCESS && secretLength == sizeof(secret);
    psa_destroy_key(id);
    if (ok) {
        size_t hashLength = 0;
        ok = psa_hash_compute(PSA_ALG_SHA_256, secret, sizeof(secret), sharedKey, 32, &hashLength) == PSA_SUCCESS && hashLength == 32;
    }
    memset(secret, 0, sizeof(secret));
    return ok;
}

/** 13 bytes: packet id (4), extra nonce (4), sender (4), 0. The extra nonce replaces the upper half of the 64-bit packet id. */
void makePkiNonce(uint32_t packetId, uint32_t from, uint32_t extraNonce, uint8_t nonce[13]) {
    memset(nonce, 0, 13);
    for (int i = 0; i < 4; i++) {
        nonce[i] = (uint8_t)(packetId >> (8 * i));
        nonce[4 + i] = (uint8_t)(extraNonce >> (8 * i));
        nonce[8 + i] = (uint8_t)(from >> (8 * i));
    }
}

bool importAesKey(const uint8_t sharedKey[32], psa_key_usage_t usage, psa_key_id_t* id) {
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_algorithm(&attributes, PKI_AEAD_ALGORITHM);
    psa_set_key_usage_flags(&attributes, usage);
    return psa_import_key(&attributes, sharedKey, 32, id) == PSA_SUCCESS;
}

} // namespace

bool meshtastic_generate_key_pair(MeshtasticKeyPair* keyPair) {
    psa_crypto_init();
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&attributes, 255);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDH);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    if (psa_generate_key(&attributes, &id) != PSA_SUCCESS) {
        return false;
    }
    size_t privateLength = 0;
    size_t publicLength = 0;
    const bool ok = psa_export_key(id, keyPair->privateKey, sizeof(keyPair->privateKey), &privateLength) == PSA_SUCCESS &&
        privateLength == MESHTASTIC_PUBLIC_KEY_SIZE &&
        psa_export_public_key(id, keyPair->publicKey, sizeof(keyPair->publicKey), &publicLength) == PSA_SUCCESS &&
        publicLength == MESHTASTIC_PUBLIC_KEY_SIZE;
    psa_destroy_key(id);
    return ok;
}

bool meshtastic_public_key_from_private(const uint8_t privateKey[MESHTASTIC_PUBLIC_KEY_SIZE], uint8_t publicKey[MESHTASTIC_PUBLIC_KEY_SIZE]) {
    psa_crypto_init();
    const psa_key_id_t id = importPrivateKey(privateKey);
    if (id == PSA_KEY_ID_NULL) {
        return false;
    }
    size_t length = 0;
    const bool ok = psa_export_public_key(id, publicKey, MESHTASTIC_PUBLIC_KEY_SIZE, &length) == PSA_SUCCESS && length == MESHTASTIC_PUBLIC_KEY_SIZE;
    psa_destroy_key(id);
    return ok;
}

bool meshtastic_pki_encrypt(const uint8_t privateKey[MESHTASTIC_PUBLIC_KEY_SIZE], const uint8_t peerPublicKey[MESHTASTIC_PUBLIC_KEY_SIZE], uint32_t packetId, uint32_t from, uint32_t extraNonce, const uint8_t* input, size_t length, uint8_t* output) {
    uint8_t sharedKey[32];
    if (extraNonce == 0 || !deriveSharedKey(privateKey, peerPublicKey, sharedKey)) {
        return false;
    }
    psa_key_id_t id = PSA_KEY_ID_NULL;
    const bool imported = importAesKey(sharedKey, PSA_KEY_USAGE_ENCRYPT, &id);
    memset(sharedKey, 0, sizeof(sharedKey));
    if (!imported) {
        return false;
    }
    uint8_t nonce[13];
    makePkiNonce(packetId, from, extraNonce, nonce);
    // The output is the ciphertext followed by the 8-byte tag
    size_t written = 0;
    const bool ok = psa_aead_encrypt(id, PKI_AEAD_ALGORITHM, nonce, sizeof(nonce), nullptr, 0, input, length, output, length + 8, &written) == PSA_SUCCESS && written == length + 8;
    psa_destroy_key(id);
    if (ok) {
        for (int i = 0; i < 4; i++) {
            output[length + 8 + i] = (uint8_t)(extraNonce >> (8 * i));
        }
    }
    return ok;
}

bool meshtastic_pki_decrypt(const uint8_t privateKey[MESHTASTIC_PUBLIC_KEY_SIZE], const uint8_t peerPublicKey[MESHTASTIC_PUBLIC_KEY_SIZE], uint32_t packetId, uint32_t from, const uint8_t* input, size_t length, uint8_t* output) {
    if (length <= MESHTASTIC_PKI_OVERHEAD) {
        return false;
    }
    const size_t payloadLength = length - MESHTASTIC_PKI_OVERHEAD;
    const uint8_t* extra = input + payloadLength + 8;
    const uint32_t extraNonce = extra[0] | (extra[1] << 8) | (extra[2] << 16) | ((uint32_t)extra[3] << 24);
    uint8_t sharedKey[32];
    if (!deriveSharedKey(privateKey, peerPublicKey, sharedKey)) {
        return false;
    }
    psa_key_id_t id = PSA_KEY_ID_NULL;
    const bool imported = importAesKey(sharedKey, PSA_KEY_USAGE_DECRYPT, &id);
    memset(sharedKey, 0, sizeof(sharedKey));
    if (!imported) {
        return false;
    }
    uint8_t nonce[13];
    makePkiNonce(packetId, from, extraNonce, nonce);
    size_t written = 0;
    const bool ok = psa_aead_decrypt(id, PKI_AEAD_ALGORITHM, nonce, sizeof(nonce), nullptr, 0, input, payloadLength + 8, output, payloadLength, &written) == PSA_SUCCESS && written == payloadLength;
    psa_destroy_key(id);
    return ok;
}

bool meshtastic_encode(const pb_msgdesc_t* fields, const void* message, uint8_t* buffer, size_t capacity, size_t* length) {
    pb_ostream_t stream = pb_ostream_from_buffer(buffer, capacity);
    if (!pb_encode(&stream, fields, message)) {
        return false;
    }
    *length = stream.bytes_written;
    return true;
}

bool meshtastic_decode(const pb_msgdesc_t* fields, const uint8_t* bytes, size_t length, void* message) {
    pb_istream_t stream = pb_istream_from_buffer(bytes, length);
    return pb_decode(&stream, fields, message);
}

bool meshtastic_wants_response(const meshtastic_Data& data) {
    return data.want_response || (data.has_bitfield && (data.bitfield & BITFIELD_WANT_RESPONSE) != 0);
}

namespace {

constexpr auto* CHANNEL_URL_PREFIX = "https://meshtastic.org/e/?add=true#";

/** URL-safe base64 without padding. @return false when it doesn't fit */
bool toBase64Url(const uint8_t* data, size_t length, char* output, size_t outputSize) {
    static constexpr char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t written = 0;
    for (size_t i = 0; i < length; i += 3) {
        const uint32_t group = (data[i] << 16) | ((i + 1 < length ? data[i + 1] : 0) << 8) | (i + 2 < length ? data[i + 2] : 0);
        const size_t characters = (length - i >= 3) ? 4 : (length - i) + 1;
        for (size_t c = 0; c < characters; c++) {
            if (written + 1 >= outputSize) {
                return false;
            }
            output[written++] = ALPHABET[(group >> (18 - 6 * c)) & 0x3F];
        }
    }
    if (written >= outputSize) {
        return false;
    }
    output[written] = '\0';
    return true;
}

} // namespace

bool meshtastic_build_channel_url(const char* name, const uint8_t* psk, size_t pskLength, char* url, size_t urlSize) {
    meshtastic_ChannelSet channelSet = meshtastic_ChannelSet_init_zero;
    meshtastic_ChannelSettings& settings = channelSet.settings[0];
    if (strlen(name) >= sizeof(settings.name) || pskLength > sizeof(settings.psk.bytes)) {
        return false;
    }
    channelSet.settings_count = 1;
    strcpy(settings.name, name);
    memcpy(settings.psk.bytes, psk, pskLength);
    settings.psk.size = static_cast<pb_size_t>(pskLength);

    uint8_t encoded[meshtastic_ChannelSettings_size + 8];
    size_t length;
    const size_t prefixLength = strlen(CHANNEL_URL_PREFIX);
    if (!meshtastic_encode(meshtastic_ChannelSet_fields, &channelSet, encoded, sizeof(encoded), &length) || urlSize <= prefixLength) {
        return false;
    }
    memcpy(url, CHANNEL_URL_PREFIX, prefixLength);
    return toBase64Url(encoded, length, url + prefixLength, urlSize - prefixLength);
}

tt::std::string meshtastic_node_id(uint32_t nodeNum) {
    char id[12];
    snprintf(id, sizeof(id), "!%08x", (unsigned)nodeNum);
    return id;
}
