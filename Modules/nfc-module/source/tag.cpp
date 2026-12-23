// SPDX-License-Identifier: Apache-2.0
#include <nfc/ndef.h>
#include <nfc/tag.h>

#include <tactility/device.h>

#include <algorithm>
#include <cstring>

constexpr size_t BLOCK_SIZE = 4;
constexpr uint32_t READ_TIMEOUT_MS = 20;
constexpr uint32_t WRITE_TIMEOUT_MS = 40;

constexpr uint8_t TYPE2_COMMAND_READ = 0x30;
constexpr uint8_t TYPE2_COMMAND_GET_VERSION = 0x60;
constexpr size_t TYPE2_READ_LENGTH = 16;
constexpr uint8_t TYPE2_CAPABILITY_PAGE = 3;
constexpr uint8_t TYPE2_MAGIC = 0xE1;

constexpr uint8_t TYPE5_FLAGS_ADDRESSED = 0x22;
constexpr uint8_t TYPE5_RESPONSE_ERROR = 0x01;
constexpr uint8_t TYPE5_COMMAND_READ = 0x20;
constexpr uint8_t TYPE5_COMMAND_WRITE = 0x21;
constexpr uint8_t TYPE5_COMMAND_SYSTEM_INFO = 0x2B;
constexpr uint8_t TYPE5_SYSTEM_INFO_DSFID = 1 << 0;
constexpr uint8_t TYPE5_SYSTEM_INFO_AFI = 1 << 1;
constexpr uint8_t TYPE5_SYSTEM_INFO_SIZE = 1 << 2;
constexpr uint8_t TYPE5_MAGIC = 0xE1;
constexpr uint8_t TYPE5_VERSION_1_READ_WRITE = 0x40;

/** Blocks have an 8 bit address */
constexpr size_t BLOCK_COUNT_LIMIT = 256;

constexpr uint8_t TLV_NULL = 0x00;
constexpr uint8_t TLV_LOCK_CONTROL = 0x01;
constexpr uint8_t TLV_MEMORY_CONTROL = 0x02;
constexpr uint8_t TLV_NDEF = 0x03;
constexpr uint8_t TLV_TERMINATOR = 0xFE;
constexpr uint8_t TLV_LONG_LENGTH = 0xFF;

// SAK values
constexpr uint8_t SAK_TYPE2 = 0x00;
constexpr uint8_t SAK_MIFARE_CLASSIC_1K = 0x08;
constexpr uint8_t SAK_MIFARE_MINI = 0x09;
constexpr uint8_t SAK_MIFARE_CLASSIC_4K = 0x18;
constexpr uint8_t SAK_ISO14443_4 = 0x20;

namespace {

/** The memory of a tag that holds TLV blocks: a type, a length and a value */
struct Storage {
    Device* device;
    const NfcTag* tag;
    /** The block where the data starts */
    size_t first_block = 0;
    /** The length of the data in bytes. 0 when the tag isn't formatted. */
    size_t length = 0;
    bool writable = false;
    // The data that was read last
    uint8_t cache[TYPE2_READ_LENGTH] {};
    size_t cache_offset = 0;
    size_t cache_length = 0;
};

/** Where the NDEF message is, or where it has to go */
struct MessageLocation {
    size_t tlv_offset = 0;
    bool found = false;
    size_t message_offset = 0;
    size_t message_length = 0;
};

bool is_type2(const NfcTag& tag) {
    return tag.technology == NFC_TECHNOLOGY_ISO14443A && tag.sak == SAK_TYPE2;
}

bool is_type5(const NfcTag& tag) {
    return tag.technology == NFC_TECHNOLOGY_ISO15693;
}

error_t transceive_type5(const Storage& storage, uint8_t command, const uint8_t* parameters, size_t parameters_length, uint8_t* response, size_t capacity, size_t* response_length, uint32_t timeout_ms) {
    uint8_t request[10 + 1 + BLOCK_SIZE] = {TYPE5_FLAGS_ADDRESSED, command};
    std::reverse_copy(storage.tag->uid, storage.tag->uid + 8, request + 2);
    memcpy(request + 10, parameters, parameters_length);
    const error_t error = nfc_transceive(storage.device, request, 10 + parameters_length, response, capacity, response_length, timeout_ms);
    if (error != ERROR_NONE) return error;
    if (*response_length < 1) return ERROR_IO;
    return (response[0] & TYPE5_RESPONSE_ERROR) != 0 ? ERROR_NOT_ALLOWED : ERROR_NONE;
}

/** Reads one block, or more when the tag returns more at once. data has to hold TYPE2_READ_LENGTH bytes. */
error_t read_blocks(const Storage& storage, size_t block, uint8_t* data, size_t* length) {
    const auto address = static_cast<uint8_t>(block);
    if (is_type2(*storage.tag)) {
        const uint8_t request[] = {TYPE2_COMMAND_READ, address};
        const error_t error = nfc_transceive(storage.device, request, sizeof(request), data, TYPE2_READ_LENGTH, length, READ_TIMEOUT_MS);
        if (error != ERROR_NONE) return error;
        return *length == TYPE2_READ_LENGTH ? ERROR_NONE : ERROR_IO;
    }
    uint8_t response[1 + BLOCK_SIZE];
    size_t response_length = 0;
    const error_t error = transceive_type5(storage, TYPE5_COMMAND_READ, &address, 1, response, sizeof(response), &response_length, READ_TIMEOUT_MS);
    // Tags with larger blocks have a longer response
    if (error == ERROR_BUFFER_OVERFLOW) return ERROR_NOT_SUPPORTED;
    if (error != ERROR_NONE) return error;
    if (response_length != sizeof(response)) return ERROR_NOT_SUPPORTED;
    memcpy(data, response + 1, BLOCK_SIZE);
    *length = BLOCK_SIZE;
    return ERROR_NONE;
}

error_t write_block(const Storage& storage, size_t block, const uint8_t data[BLOCK_SIZE]) {
    const auto address = static_cast<uint8_t>(block);
    if (is_type2(*storage.tag)) {
        return nfc_type2_write_page(storage.device, address, data);
    }
    uint8_t parameters[1 + BLOCK_SIZE] = {address};
    memcpy(parameters + 1, data, BLOCK_SIZE);
    uint8_t response[2];
    size_t response_length = 0;
    return transceive_type5(storage, TYPE5_COMMAND_WRITE, parameters, sizeof(parameters), response, sizeof(response), &response_length, WRITE_TIMEOUT_MS);
}

/** Reads the capability container, which tells whether and where the tag holds NDEF data */
error_t open_storage(Device* device, const NfcTag* tag, Storage* storage, bool* blank) {
    *blank = false;
    storage->device = device;
    storage->tag = tag;
    if (!is_type2(*tag) && !is_type5(*tag)) return ERROR_NOT_SUPPORTED;

    const size_t capability_block = is_type2(*tag) ? TYPE2_CAPABILITY_PAGE : 0;
    uint8_t capability[TYPE2_READ_LENGTH];
    size_t length = 0;
    const error_t error = read_blocks(*storage, capability_block, capability, &length);
    if (error != ERROR_NONE) return error;

    storage->first_block = capability_block + 1;
    if (is_type2(*tag)) {
        if (capability[0] != TYPE2_MAGIC) return ERROR_NOT_SUPPORTED;
        storage->writable = (capability[3] & 0x0F) == 0;
    } else {
        *blank = std::all_of(capability, capability + BLOCK_SIZE, [](uint8_t value) { return value == 0; });
        if (capability[0] != TYPE5_MAGIC) return ERROR_NOT_SUPPORTED;
        storage->writable = (capability[1] & 0x03) == 0;
    }
    storage->length = std::min<size_t>(capability[2] * 8U, (BLOCK_COUNT_LIMIT - storage->first_block) * BLOCK_SIZE);
    return storage->length > 0 ? ERROR_NONE : ERROR_NOT_SUPPORTED;
}

/** Writes the capability container of an ISO 15693 tag */
error_t format_type5(Storage* storage) {
    // Flags, information flags, UID, optional DSFID, optional AFI, block count and block size, and IC reference
    uint8_t response[15];
    size_t length = 0;
    error_t error = transceive_type5(*storage, TYPE5_COMMAND_SYSTEM_INFO, nullptr, 0, response, sizeof(response), &length, READ_TIMEOUT_MS);
    if (error != ERROR_NONE) return error;
    if (length < 2 || (response[1] & TYPE5_SYSTEM_INFO_SIZE) == 0) return ERROR_NOT_SUPPORTED;
    size_t offset = 10;
    if ((response[1] & TYPE5_SYSTEM_INFO_DSFID) != 0) offset++;
    if ((response[1] & TYPE5_SYSTEM_INFO_AFI) != 0) offset++;
    if (length < offset + 2) return ERROR_IO;
    const size_t block_count = response[offset] + 1U;
    if ((response[offset + 1] & 0x1F) + 1U != BLOCK_SIZE || block_count < 4) return ERROR_NOT_SUPPORTED;

    // The size counts in units of 8 bytes, without the block of the capability container
    const auto size = static_cast<uint8_t>(std::min<size_t>((block_count - 1) * BLOCK_SIZE / 8, UINT8_MAX));
    const uint8_t capability[BLOCK_SIZE] = {TYPE5_MAGIC, TYPE5_VERSION_1_READ_WRITE, size, 0};
    error = write_block(*storage, 0, capability);
    if (error != ERROR_NONE) return error;
    storage->length = std::min<size_t>(size * 8U, (BLOCK_COUNT_LIMIT - 1) * BLOCK_SIZE);
    storage->writable = true;
    return ERROR_NONE;
}

error_t read_byte(Storage* storage, size_t offset, uint8_t* value) {
    if (offset >= storage->length) return ERROR_INVALID_ARGUMENT;
    if (offset < storage->cache_offset || offset >= storage->cache_offset + storage->cache_length) {
        storage->cache_length = 0;
        const size_t block = offset / BLOCK_SIZE;
        size_t length = 0;
        const error_t error = read_blocks(*storage, storage->first_block + block, storage->cache, &length);
        if (error != ERROR_NONE) return error;
        storage->cache_offset = block * BLOCK_SIZE;
        storage->cache_length = length;
    }
    *value = storage->cache[offset - storage->cache_offset];
    return ERROR_NONE;
}

/** Tells whether the bytes that a lock control or memory control TLV block reserves are within the data */
error_t check_reserved_bytes(Storage* storage, uint8_t type, size_t value_offset) {
    uint8_t value[3];
    for (size_t i = 0; i < sizeof(value); i++) {
        const error_t error = read_byte(storage, value_offset + i, &value[i]);
        if (error != ERROR_NONE) return error;
    }
    const size_t start = (value[0] >> 4) * (1U << (value[2] & 0x0F)) + (value[0] & 0x0F);
    // Lock control counts bits and memory control counts bytes
    const size_t count = value[1] == 0 ? 256 : value[1];
    const size_t end = start + (type == TLV_LOCK_CONTROL ? (count + 7) / 8 : count);
    const size_t data_start = storage->first_block * BLOCK_SIZE;
    return start < data_start + storage->length && end > data_start ? ERROR_NOT_SUPPORTED : ERROR_NONE;
}

error_t find_message(Storage* storage, MessageLocation* location) {
    size_t offset = 0;
    while (offset < storage->length) {
        uint8_t type = 0;
        error_t error = read_byte(storage, offset, &type);
        if (error != ERROR_NONE) return error;
        if (type == TLV_TERMINATOR) return ERROR_NONE;
        if (type == TLV_NULL) {
            offset++;
            continue;
        }

        uint8_t length_bytes[3] = {};
        error = read_byte(storage, offset + 1, &length_bytes[0]);
        if (error != ERROR_NONE) return error;
        size_t value_offset = offset + 2;
        size_t value_length = length_bytes[0];
        if (length_bytes[0] == TLV_LONG_LENGTH) {
            error = read_byte(storage, offset + 2, &length_bytes[1]);
            if (error == ERROR_NONE) error = read_byte(storage, offset + 3, &length_bytes[2]);
            if (error != ERROR_NONE) return error;
            value_offset = offset + 4;
            value_length = (length_bytes[1] << 8) | length_bytes[2];
        }
        if (value_offset + value_length > storage->length) return ERROR_INVALID_ARGUMENT;
        if (type == TLV_NDEF) {
            location->tlv_offset = offset;
            location->found = true;
            location->message_offset = value_offset;
            location->message_length = value_length;
            return ERROR_NONE;
        }
        if (is_type2(*storage->tag) && (type == TLV_LOCK_CONTROL || type == TLV_MEMORY_CONTROL) && value_length == 3) {
            error = check_reserved_bytes(storage, type, value_offset);
            if (error != ERROR_NONE) return error;
        }
        offset = value_offset + value_length;
        // The message goes after the TLV blocks that describe the memory
        location->tlv_offset = offset;
    }
    return ERROR_NONE;
}

/** The longest message that fits when its TLV block starts at the offset */
size_t get_capacity(const Storage& storage, size_t tlv_offset) {
    const size_t available = storage.length - tlv_offset;
    if (available < 2) return 0;
    if (available - 2 < TLV_LONG_LENGTH) return available - 2;
    return std::max<size_t>(available - 4, TLV_LONG_LENGTH - 1);
}

const char* get_type2_name(Device* device) {
    constexpr uint8_t request[] = {TYPE2_COMMAND_GET_VERSION};
    uint8_t version[8];
    size_t length = 0;
    if (nfc_transceive(device, request, sizeof(request), version, sizeof(version), &length, READ_TIMEOUT_MS) != ERROR_NONE) {
        // Tags that don't know the command have to be selected again
        NfcTag tag;
        return nfc_detect(device, NFC_TECHNOLOGY_ISO14443A, &tag) == ERROR_NONE ? "NFC Forum Type 2" : nullptr;
    }
    if (length == sizeof(version) && version[1] == 0x04) {
        // The product type and the storage size
        if (version[2] == 0x03) return "MIFARE Ultralight";
        if (version[2] == 0x04) {
            switch (version[6]) {
                case 0x0B:
                    return "NTAG210";
                case 0x0E:
                    return "NTAG212";
                case 0x0F:
                    return "NTAG213";
                case 0x11:
                    return "NTAG215";
                case 0x13:
                    return "NTAG216";
                default:
                    return "NTAG";
            }
        }
    }
    return "NFC Forum Type 2";
}

const char* get_name(const NfcTag& tag) {
    if (tag.technology == NFC_TECHNOLOGY_FELICA) return "FeliCa";
    if (tag.technology == NFC_TECHNOLOGY_ISO15693) {
        // The second byte of the UID is the manufacturer
        return tag.uid[1] == 0x04 ? "ICODE" : "ISO 15693";
    }
    switch (tag.sak) {
        case SAK_MIFARE_CLASSIC_1K:
            return "MIFARE Classic 1K";
        case SAK_MIFARE_MINI:
            return "MIFARE Mini";
        case SAK_MIFARE_CLASSIC_4K:
            return "MIFARE Classic 4K";
        default:
            return (tag.sak & SAK_ISO14443_4) != 0 ? "ISO 14443-4" : "ISO 14443A";
    }
}

} // namespace

extern "C" {

error_t nfc_tag_get_info(Device* device, const NfcTag* tag, NfcTagInfo* info) {
    *info = {};
    info->name = is_type2(*tag) ? get_type2_name(device) : get_name(*tag);
    if (info->name == nullptr) return ERROR_TIMEOUT;

    Storage storage;
    bool blank = false;
    error_t error = open_storage(device, tag, &storage, &blank);
    if (error == ERROR_NOT_SUPPORTED) {
        // A blank tag is formatted when a message is written
        info->supports_ndef = blank;
        info->writable = blank;
        return ERROR_NONE;
    }
    if (error != ERROR_NONE) return error;

    MessageLocation location;
    error = find_message(&storage, &location);
    if (error == ERROR_NOT_SUPPORTED) return ERROR_NONE;
    if (error != ERROR_NONE && error != ERROR_INVALID_ARGUMENT) return error;
    info->supports_ndef = true;
    info->writable = storage.writable;
    info->capacity = get_capacity(storage, location.tlv_offset);
    return ERROR_NONE;
}

error_t nfc_tag_read_ndef(Device* device, const NfcTag* tag, uint8_t* message, size_t capacity, size_t* length) {
    Storage storage;
    bool blank = false;
    error_t error = open_storage(device, tag, &storage, &blank);
    if (error == ERROR_NOT_SUPPORTED && blank) return ERROR_NOT_FOUND;
    if (error != ERROR_NONE) return error;

    MessageLocation location;
    error = find_message(&storage, &location);
    if (error != ERROR_NONE) return error;
    if (!location.found || location.message_length == 0) return ERROR_NOT_FOUND;
    if (location.message_length > capacity) return ERROR_BUFFER_OVERFLOW;
    for (size_t i = 0; i < location.message_length; i++) {
        error = read_byte(&storage, location.message_offset + i, &message[i]);
        if (error != ERROR_NONE) return error;
    }
    *length = location.message_length;
    return ERROR_NONE;
}

error_t nfc_tag_write_ndef(Device* device, const NfcTag* tag, const uint8_t* message, size_t length) {
    Storage storage;
    bool blank = false;
    error_t error = open_storage(device, tag, &storage, &blank);
    if (error == ERROR_NOT_SUPPORTED && blank) error = format_type5(&storage);
    if (error != ERROR_NONE) return error;
    if (!storage.writable) return ERROR_NOT_ALLOWED;

    MessageLocation location;
    error = find_message(&storage, &location);
    // A damaged message is replaced at the position that was found so far
    if (error != ERROR_NONE && error != ERROR_INVALID_ARGUMENT) return error;
    const size_t start = location.tlv_offset;
    // An empty message also needs a type and a length
    if (storage.length - start < 2 || length > get_capacity(storage, start)) return ERROR_BUFFER_OVERFLOW;

    uint8_t header[4] = {TLV_NDEF, static_cast<uint8_t>(length)};
    size_t header_length = 2;
    if (length >= TLV_LONG_LENGTH) {
        header[1] = TLV_LONG_LENGTH;
        header[2] = static_cast<uint8_t>(length >> 8);
        header[3] = static_cast<uint8_t>(length);
        header_length = 4;
    }
    const size_t message_start = start + header_length;
    const size_t message_end = message_start + length;

    const size_t first = start / BLOCK_SIZE;
    // The bytes before the message in its first block stay the same
    uint8_t preserved[BLOCK_SIZE] = {};
    for (size_t offset = first * BLOCK_SIZE; offset < start; offset++) {
        error = read_byte(&storage, offset, &preserved[offset % BLOCK_SIZE]);
        if (error != ERROR_NONE) return error;
    }

    const size_t length_offset = start + 1;
    const auto write_data_block = [&](size_t block, bool as_empty) {
        uint8_t data[BLOCK_SIZE] = {};
        for (size_t i = 0; i < BLOCK_SIZE; i++) {
            const size_t offset = block * BLOCK_SIZE + i;
            if (offset < start) data[i] = preserved[i];
            else if (as_empty && offset == length_offset)
                data[i] = 0;
            else if (offset < message_start)
                data[i] = header[offset - start];
            else if (offset < message_end)
                data[i] = message[offset - message_start];
            else if (offset == message_end)
                data[i] = TLV_TERMINATOR;
        }
        return write_block(storage, storage.first_block + block, data);
    };

    // The length is written last, so an interrupted write leaves an empty message
    const size_t length_block = length_offset / BLOCK_SIZE;
    error = write_data_block(length_block, true);
    if (error != ERROR_NONE) return error;
    const size_t last = std::min(message_end, storage.length - 1) / BLOCK_SIZE;
    for (size_t block = first; block <= last; block++) {
        if (block == length_block) continue;
        error = write_data_block(block, false);
        if (error != ERROR_NONE) return error;
    }
    return write_data_block(length_block, false);
}
}
