// SPDX-License-Identifier: Apache-2.0
#include <mesh_meshcore/meshcore_protocol.h>

#include <mesh/mesh.h>

#include <cstdio>
#include <cstring>

const uint8_t MESHCORE_PUBLIC_CHANNEL_KEY[16] = {
    0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a, 0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72
};

void meshcore_hashtag_channel_key(const char* name, uint8_t key[16]) {
    meshcore_sha256(key, 16, reinterpret_cast<const uint8_t*>(name), strlen(name));
}

void meshcore_scope_key(const char* name, uint8_t key[16]) {
    char hashtag[MESH_NAME_MAX_LENGTH + 2];
    snprintf(hashtag, sizeof(hashtag), "%s%s", name[0] == '#' ? "" : "#", name);
    meshcore_hashtag_channel_key(hashtag, key);
}

bool meshcore_transport_code(const uint8_t key[16], uint8_t payloadType, const uint8_t* payload, size_t payloadLength, uint16_t* code) {
    uint8_t message[1 + 255];
    if (payloadLength >= sizeof(message)) {
        return false;
    }
    message[0] = payloadType;
    memcpy(message + 1, payload, payloadLength);
    uint8_t mac[32];
    if (!meshcore_hmac_sha256(key, 16, message, 1 + payloadLength, mac)) {
        return false;
    }
    const uint16_t value = static_cast<uint16_t>(mac[0] | (mac[1] << 8));
    if (value == 0x0000) {
        *code = 0x0001;
    } else {
        *code = (value == 0xFFFF) ? 0xFFFE : value;
    }
    return true;
}

bool meshcore_build_contact_uri(const char* name, const uint8_t publicKey[MESHCORE_PUBLIC_KEY_SIZE], uint8_t type, char* uri, size_t uriSize) {
    size_t length = 0;
    const auto append = [&](char character) {
        if (length + 1 >= uriSize) {
            return false;
        }
        uri[length++] = character;
        return true;
    };
    const auto appendText = [&](const char* text) {
        for (; *text != '\0'; text++) {
            if (!append(*text)) {
                return false;
            }
        }
        return true;
    };

    static const char HEX_DIGITS[] = "0123456789abcdef";
    if (!appendText("meshcore://contact/add?name=")) {
        return false;
    }
    // Percent-encoded, with a plus for a space like the MeshCore app does
    for (const char* character = name; *character != '\0'; character++) {
        const auto byte = static_cast<uint8_t>(*character);
        const bool unreserved = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
            byte == '-' || byte == '.' || byte == '_' || byte == '~';
        const bool ok = unreserved ? append(*character)
            : (byte == ' ' ? append('+') : (append('%') && append(HEX_DIGITS[byte >> 4]) && append(HEX_DIGITS[byte & 0x0F])));
        if (!ok) {
            return false;
        }
    }
    if (!appendText("&public_key=")) {
        return false;
    }
    for (size_t i = 0; i < MESHCORE_PUBLIC_KEY_SIZE; i++) {
        if (!append(HEX_DIGITS[publicKey[i] >> 4]) || !append(HEX_DIGITS[publicKey[i] & 0x0F])) {
            return false;
        }
    }
    char suffix[16];
    snprintf(suffix, sizeof(suffix), "&type=%u", (unsigned)type);
    if (!appendText(suffix)) {
        return false;
    }
    uri[length] = '\0';
    return true;
}
