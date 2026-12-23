// SPDX-License-Identifier: Apache-2.0
#include <nfc/ndef.h>

#include <algorithm>
#include <cstring>

constexpr uint8_t FLAG_MESSAGE_BEGIN = 1 << 7;
constexpr uint8_t FLAG_MESSAGE_END = 1 << 6;
constexpr uint8_t FLAG_CHUNK = 1 << 5;
constexpr uint8_t FLAG_SHORT_RECORD = 1 << 4;
constexpr uint8_t FLAG_ID_LENGTH = 1 << 3;
constexpr uint8_t TYPE_NAME_FORMAT_MASK = 0x07;

constexpr uint8_t FORMAT_EMPTY = 0;
constexpr uint8_t FORMAT_WELL_KNOWN = 1;
constexpr uint8_t FORMAT_MIME = 2;

constexpr uint8_t TEXT_UTF16 = 1 << 7;
constexpr uint8_t TEXT_LANGUAGE_LENGTH_MASK = 0x3F;

constexpr const char* WIFI_MIME_TYPE = "application/vnd.wfa.wsc";
// The attributes of Wi-Fi Simple Configuration
constexpr uint16_t WIFI_CREDENTIAL = 0x100E;
constexpr uint16_t WIFI_NETWORK_INDEX = 0x1026;
constexpr uint16_t WIFI_SSID = 0x1045;
constexpr uint16_t WIFI_AUTHENTICATION_TYPE = 0x1003;
constexpr uint16_t WIFI_ENCRYPTION_TYPE = 0x100F;
constexpr uint16_t WIFI_NETWORK_KEY = 0x1027;
constexpr uint16_t WIFI_MAC_ADDRESS = 0x1020;
constexpr uint16_t WIFI_AUTHENTICATION_OPEN = 0x0001;
constexpr uint16_t WIFI_AUTHENTICATION_WPA2_PERSONAL = 0x0020;
constexpr uint16_t WIFI_ENCRYPTION_NONE = 0x0001;
constexpr uint16_t WIFI_ENCRYPTION_AES = 0x0008;

/** The beginnings of URIs that a record stores as one byte, which is the index */
static const char* const URI_PREFIXES[] = {
    "", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
    "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://", "nfs://", "ftp://", "dav://",
    "news:", "telnet://", "imap:", "rtsp://", "urn:", "pop:", "sip:", "sips:", "tftp:", "btspp://", "btl2cap://",
    "btgoep://", "tcpobex://", "irdaobex://", "file://", "urn:epc:id:", "urn:epc:tag:", "urn:epc:pat:",
    "urn:epc:raw:", "urn:epc:", "urn:nfc:"
};
constexpr size_t URI_PREFIX_COUNT = sizeof(URI_PREFIXES) / sizeof(URI_PREFIXES[0]);

static bool has_type(const NdefRecord& record, uint8_t format, const char* type) {
    return record.type_name_format == format && record.type_length == strlen(type) &&
        memcmp(record.type, type, record.type_length) == 0;
}

static NdefRecordKind get_kind(const NdefRecord& record) {
    if (record.type_name_format == FORMAT_EMPTY) return NDEF_RECORD_EMPTY;
    if (has_type(record, FORMAT_WELL_KNOWN, "T")) return NDEF_RECORD_TEXT;
    if (has_type(record, FORMAT_WELL_KNOWN, "U")) return NDEF_RECORD_URI;
    if (has_type(record, FORMAT_MIME, WIFI_MIME_TYPE)) return NDEF_RECORD_WIFI;
    return NDEF_RECORD_OTHER;
}

/** Copies as much as fits, without splitting a UTF-8 character */
static size_t copy_text(char* target, size_t target_size, const uint8_t* source, size_t length) {
    size_t copied = std::min(length, target_size - 1);
    if (copied < length) {
        while (copied > 0 && (source[copied] & 0xC0) == 0x80) {
            copied--;
        }
    }
    memcpy(target, source, copied);
    target[copied] = '\0';
    return copied;
}

static uint16_t read_uint16(const uint8_t* data) {
    return static_cast<uint16_t>((data[0] << 8) | data[1]);
}

/** Finds an attribute in a series of attributes, which have a 2 byte type and a 2 byte length */
static bool find_attribute(const uint8_t* data, size_t length, uint16_t type, const uint8_t** value, size_t* value_length) {
    size_t offset = 0;
    while (length - offset >= 4) {
        const size_t attribute_length = read_uint16(data + offset + 2);
        if (attribute_length > length - offset - 4) return false;
        if (read_uint16(data + offset) == type) {
            *value = data + offset + 4;
            *value_length = attribute_length;
            return true;
        }
        offset += 4 + attribute_length;
    }
    return false;
}

/** Writes a message as long as it fits */
class Writer {

    uint8_t* data;
    size_t capacity;
    size_t length = 0;
    bool overflow = false;

public:

    Writer(uint8_t* data, size_t capacity) : data(data), capacity(capacity) {}

    void write(const void* bytes, size_t count) {
        if (overflow || count > capacity - length) {
            overflow = true;
            return;
        }
        memcpy(data + length, bytes, count);
        length += count;
    }

    void write_uint8(uint8_t value) { write(&value, 1); }

    void write_uint16(uint16_t value) {
        write_uint8(static_cast<uint8_t>(value >> 8));
        write_uint8(static_cast<uint8_t>(value));
    }

    /** Writes everything of a message with one record, except for its payload */
    void write_header(uint8_t format, const char* type, size_t payload_length) {
        const bool is_short = payload_length <= UINT8_MAX;
        const size_t type_length = strlen(type);
        write_uint8(FLAG_MESSAGE_BEGIN | FLAG_MESSAGE_END | (is_short ? FLAG_SHORT_RECORD : 0) | format);
        write_uint8(static_cast<uint8_t>(type_length));
        if (!is_short) {
            write_uint16(static_cast<uint16_t>(payload_length >> 16));
            write_uint8(static_cast<uint8_t>(payload_length >> 8));
        }
        write_uint8(static_cast<uint8_t>(payload_length));
        write(type, type_length);
    }

    void write_attribute(uint16_t type, const void* value, size_t value_length) {
        write_uint16(type);
        write_uint16(static_cast<uint16_t>(value_length));
        write(value, value_length);
    }

    void write_attribute_uint16(uint16_t type, uint16_t value) {
        write_uint16(type);
        write_uint16(2);
        write_uint16(value);
    }

    error_t finish(size_t* out_length) const {
        if (overflow) return ERROR_BUFFER_OVERFLOW;
        *out_length = length;
        return ERROR_NONE;
    }
};

extern "C" {

error_t ndef_read_record(const uint8_t* message, size_t length, size_t* offset, NdefRecord* record) {
    size_t position = *offset;
    if (position >= length) return ERROR_NOT_FOUND;

    const uint8_t flags = message[position++];
    if ((flags & FLAG_CHUNK) != 0) return ERROR_NOT_SUPPORTED;
    const size_t length_size = (flags & FLAG_SHORT_RECORD) != 0 ? 1 : 4;
    const size_t id_length_size = (flags & FLAG_ID_LENGTH) != 0 ? 1 : 0;
    if (length - position < 1 + length_size + id_length_size) return ERROR_INVALID_ARGUMENT;

    const uint8_t type_length = message[position++];
    size_t payload_length = 0;
    for (size_t i = 0; i < length_size; i++) {
        payload_length = (payload_length << 8) | message[position++];
    }
    const uint8_t id_length = id_length_size != 0 ? message[position++] : 0;

    const size_t remaining = length - position;
    const size_t names_length = static_cast<size_t>(type_length) + id_length;
    if (names_length > remaining || payload_length > remaining - names_length) return ERROR_INVALID_ARGUMENT;

    record->type_name_format = flags & TYPE_NAME_FORMAT_MASK;
    record->type = message + position;
    record->type_length = type_length;
    record->payload = message + position + names_length;
    record->payload_length = payload_length;
    record->kind = get_kind(*record);
    // Anything after the last record isn't part of the message
    *offset = (flags & FLAG_MESSAGE_END) != 0 ? length : position + names_length + payload_length;
    return ERROR_NONE;
}

error_t ndef_get_text(const NdefRecord* record, char* text, size_t text_size) {
    if (record->kind != NDEF_RECORD_TEXT || record->payload_length < 1) return ERROR_INVALID_ARGUMENT;
    const uint8_t status = record->payload[0];
    const size_t start = 1 + (status & TEXT_LANGUAGE_LENGTH_MASK);
    if (start > record->payload_length) return ERROR_INVALID_ARGUMENT;
    if ((status & TEXT_UTF16) != 0) return ERROR_NOT_SUPPORTED;
    copy_text(text, text_size, record->payload + start, record->payload_length - start);
    return ERROR_NONE;
}

error_t ndef_get_uri(const NdefRecord* record, char* uri, size_t uri_size) {
    if (record->kind != NDEF_RECORD_URI || record->payload_length < 1) return ERROR_INVALID_ARGUMENT;
    const uint8_t prefix_index = record->payload[0];
    const char* prefix = prefix_index < URI_PREFIX_COUNT ? URI_PREFIXES[prefix_index] : "";
    const size_t copied = copy_text(uri, uri_size, reinterpret_cast<const uint8_t*>(prefix), strlen(prefix));
    copy_text(uri + copied, uri_size - copied, record->payload + 1, record->payload_length - 1);
    return ERROR_NONE;
}

error_t ndef_get_wifi(const NdefRecord* record, NdefWifi* wifi) {
    if (record->kind != NDEF_RECORD_WIFI) return ERROR_INVALID_ARGUMENT;
    const uint8_t* credential = nullptr;
    size_t credential_length = 0;
    if (!find_attribute(record->payload, record->payload_length, WIFI_CREDENTIAL, &credential, &credential_length)) return ERROR_INVALID_ARGUMENT;

    *wifi = {};
    const uint8_t* value = nullptr;
    size_t value_length = 0;
    if (!find_attribute(credential, credential_length, WIFI_SSID, &value, &value_length) ||
        value_length == 0 || value_length >= sizeof(wifi->ssid)) {
        return ERROR_INVALID_ARGUMENT;
    }
    memcpy(wifi->ssid, value, value_length);
    if (find_attribute(credential, credential_length, WIFI_NETWORK_KEY, &value, &value_length)) {
        if (value_length >= sizeof(wifi->password)) return ERROR_INVALID_ARGUMENT;
        memcpy(wifi->password, value, value_length);
    }
    return ERROR_NONE;
}

error_t ndef_create_text(const char* text, uint8_t* message, size_t capacity, size_t* length) {
    constexpr char language[] = "en";
    constexpr size_t language_length = sizeof(language) - 1;
    const size_t text_length = strlen(text);
    Writer writer(message, capacity);
    writer.write_header(FORMAT_WELL_KNOWN, "T", 1 + language_length + text_length);
    writer.write_uint8(language_length);
    writer.write(language, language_length);
    writer.write(text, text_length);
    return writer.finish(length);
}

error_t ndef_create_uri(const char* uri, uint8_t* message, size_t capacity, size_t* length) {
    size_t prefix_index = 0;
    for (size_t i = 1; i < URI_PREFIX_COUNT; i++) {
        const size_t prefix_length = strlen(URI_PREFIXES[i]);
        if (prefix_length > strlen(URI_PREFIXES[prefix_index]) && strncmp(uri, URI_PREFIXES[i], prefix_length) == 0) {
            prefix_index = i;
        }
    }
    const char* rest = uri + strlen(URI_PREFIXES[prefix_index]);
    const size_t rest_length = strlen(rest);
    Writer writer(message, capacity);
    writer.write_header(FORMAT_WELL_KNOWN, "U", 1 + rest_length);
    writer.write_uint8(static_cast<uint8_t>(prefix_index));
    writer.write(rest, rest_length);
    return writer.finish(length);
}

error_t ndef_create_wifi(const NdefWifi* wifi, uint8_t* message, size_t capacity, size_t* length) {
    constexpr uint8_t network_index = 1;
    constexpr uint8_t any_mac_address[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const size_t ssid_length = strnlen(wifi->ssid, sizeof(wifi->ssid));
    const size_t password_length = strnlen(wifi->password, sizeof(wifi->password));
    const bool open = password_length == 0;
    // 6 attributes with a header of 4 bytes, of which 4 have a fixed length
    const size_t credential_length = 6 * 4 + 1 + ssid_length + 2 + 2 + password_length + sizeof(any_mac_address);

    Writer writer(message, capacity);
    writer.write_header(FORMAT_MIME, WIFI_MIME_TYPE, 4 + credential_length);
    writer.write_uint16(WIFI_CREDENTIAL);
    writer.write_uint16(static_cast<uint16_t>(credential_length));
    writer.write_attribute(WIFI_NETWORK_INDEX, &network_index, 1);
    writer.write_attribute(WIFI_SSID, wifi->ssid, ssid_length);
    writer.write_attribute_uint16(WIFI_AUTHENTICATION_TYPE, open ? WIFI_AUTHENTICATION_OPEN : WIFI_AUTHENTICATION_WPA2_PERSONAL);
    writer.write_attribute_uint16(WIFI_ENCRYPTION_TYPE, open ? WIFI_ENCRYPTION_NONE : WIFI_ENCRYPTION_AES);
    writer.write_attribute(WIFI_NETWORK_KEY, wifi->password, password_length);
    writer.write_attribute(WIFI_MAC_ADDRESS, any_mac_address, sizeof(any_mac_address));
    return writer.finish(length);
}

error_t ndef_create_empty(uint8_t* message, size_t capacity, size_t* length) {
    Writer writer(message, capacity);
    writer.write_header(FORMAT_EMPTY, "", 0);
    return writer.finish(length);
}
}
