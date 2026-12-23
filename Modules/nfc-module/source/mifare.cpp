// SPDX-License-Identifier: Apache-2.0
#include <nfc/mifare.h>

#include <cstring>

constexpr uint32_t READ_TIMEOUT_MS = 20;
constexpr uint8_t COMMAND_READ = 0x30;
/** A tag at the edge of the field is missed now and then */
constexpr int SELECT_ATTEMPTS = 3;

constexpr uint8_t SAK_CLASSIC_1K = 0x08;
constexpr uint8_t SAK_MINI = 0x09;
constexpr uint8_t SAK_CLASSIC_4K = 0x18;

/** Sectors before this one have 4 blocks, the others 16 */
constexpr uint8_t FIRST_LARGE_SECTOR = 32;

/** The most common keys come first */
constexpr uint8_t KNOWN_KEYS[][NFC_MIFARE_KEY_LENGTH] = {
    // The factory setting
    {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF},
    // NDEF messages, and the directory of applications
    {0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7},
    {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5},
    {0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
};

/** Selects the same tag again */
static error_t select_tag(Device* device, const NfcTag& tag) {
    for (int i = 0; i < SELECT_ATTEMPTS; i++) {
        NfcTag found;
        const error_t error = nfc_detect(device, NFC_TECHNOLOGY_ISO14443A, &found);
        if (error == ERROR_NOT_FOUND) continue;
        if (error != ERROR_NONE) return error;
        const bool same = found.uid_length == tag.uid_length && memcmp(found.uid, tag.uid, tag.uid_length) == 0;
        return same ? ERROR_NONE : ERROR_TIMEOUT;
    }
    return ERROR_TIMEOUT;
}

/**
 * Reads the blocks that weren't read yet with one key.
 * @retval ERROR_NOT_ALLOWED when the key is wrong
 * @retval ERROR_NONE when the key is right, also when the access rights protect the blocks. The tag is selected.
 */
static error_t read_blocks(Device* device, const NfcTag& tag, NfcMifareKeyType key_type, const uint8_t* key, NfcMifareSector* content) {
    bool authenticated = false;
    for (uint8_t block = 0; block < content->block_count; block++) {
        if ((content->blocks_read & (1U << block)) != 0) continue;
        if (!authenticated) {
            const error_t error = nfc_mifare_authenticate(device, content->first_block, key_type, key);
            if (error == ERROR_NOT_SUPPORTED) return error;
            if (error != ERROR_NONE) {
                const error_t select_error = select_tag(device, tag);
                return select_error != ERROR_NONE ? select_error : ERROR_NOT_ALLOWED;
            }
            authenticated = true;
        }

        const uint8_t request[] = {COMMAND_READ, static_cast<uint8_t>(content->first_block + block)};
        uint8_t* data = content->data[block];
        size_t length = 0;
        const error_t error = nfc_transceive(device, request, sizeof(request), data, NFC_MIFARE_BLOCK_LENGTH, &length, READ_TIMEOUT_MS);
        if (error == ERROR_NONE && length == NFC_MIFARE_BLOCK_LENGTH) {
            if (content->blocks_read == 0) {
                content->key_type = key_type;
                memcpy(content->key, key, NFC_MIFARE_KEY_LENGTH);
            }
            content->blocks_read |= 1U << block;
            continue;
        }
        // The tag has to be selected again after it refused a command
        memset(data, 0, NFC_MIFARE_BLOCK_LENGTH);
        const error_t select_error = select_tag(device, tag);
        if (select_error != ERROR_NONE) return select_error;
        authenticated = false;
    }
    return ERROR_NONE;
}

extern "C" {

uint8_t nfc_mifare_get_sector_count(const NfcTag* tag) {
    if (tag->technology != NFC_TECHNOLOGY_ISO14443A) return 0;
    switch (tag->sak) {
        case SAK_MINI:
            return 5;
        case SAK_CLASSIC_1K:
            return 16;
        case SAK_CLASSIC_4K:
            return 40;
        default:
            return 0;
    }
}

error_t nfc_mifare_read_sector(Device* device, const NfcTag* tag, uint8_t sector, NfcMifareSector* content) {
    const uint8_t sector_count = nfc_mifare_get_sector_count(tag);
    if (sector_count == 0) return ERROR_NOT_SUPPORTED;
    if (sector >= sector_count) return ERROR_INVALID_ARGUMENT;

    *content = {};
    const bool large = sector >= FIRST_LARGE_SECTOR;
    content->block_count = large ? 16 : 4;
    content->first_block = static_cast<uint8_t>(large ? FIRST_LARGE_SECTOR * 4 + (sector - FIRST_LARGE_SECTOR) * 16 : sector * 4);
    const uint32_t all_blocks = (1U << content->block_count) - 1;

    // The access rights can allow each key to read other blocks
    constexpr NfcMifareKeyType key_types[] = {NFC_MIFARE_KEY_A, NFC_MIFARE_KEY_B};
    for (const auto key_type: key_types) {
        for (const auto& key: KNOWN_KEYS) {
            if (content->blocks_read == all_blocks) return ERROR_NONE;
            const error_t error = read_blocks(device, *tag, key_type, key, content);
            if (error == ERROR_NONE) break;
            if (error != ERROR_NOT_ALLOWED) return error;
        }
    }
    return content->blocks_read != 0 ? ERROR_NONE : ERROR_NOT_ALLOWED;
}
}
