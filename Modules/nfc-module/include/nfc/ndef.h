// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The data formats that NFC tags hold (NFC Data Exchange Format): a message is a series of records. */

enum NdefRecordKind {
    /** The record has no content, e.g. on an erased tag */
    NDEF_RECORD_EMPTY,
    NDEF_RECORD_TEXT,
    NDEF_RECORD_URI,
    /** The name and password of a Wi-Fi network */
    NDEF_RECORD_WIFI,
    /** A record of any other type */
    NDEF_RECORD_OTHER,
};

/** A record that points into the message that it was read from */
struct NdefRecord {
    enum NdefRecordKind kind;
    /** The type name format of the NDEF specification */
    uint8_t type_name_format;
    /** The type, e.g. a MIME type. It isn't null-terminated. */
    const uint8_t* type;
    uint8_t type_length;
    const uint8_t* payload;
    size_t payload_length;
};

struct NdefWifi {
    char ssid[33];
    /** An empty string for a network without password */
    char password[65];
};

/**
 * @brief Reads a record of a message.
 * @param[in] message the message
 * @param[in] length the length of the message
 * @param[in,out] offset where the record starts, which has to be 0 for the first one. It moves to the next record.
 * @param[out] record the record
 * @retval ERROR_NONE when a record was read
 * @retval ERROR_NOT_FOUND after the record that is marked as the last one, or at the end of the message
 * @retval ERROR_INVALID_ARGUMENT when a record continues after the end of the message
 * @retval ERROR_NOT_SUPPORTED when the record is split in chunks
 */
error_t ndef_read_record(const uint8_t* message, size_t length, size_t* offset, struct NdefRecord* record);

/**
 * @brief Gets the text of a text record as UTF-8.
 * @param[in] record a record of the kind NDEF_RECORD_TEXT
 * @param[out] text receives the text, which is cut off when it doesn't fit
 * @param[in] text_size the size of the buffer, at least 1
 * @retval ERROR_NOT_SUPPORTED when the text is encoded as UTF-16
 */
error_t ndef_get_text(const struct NdefRecord* record, char* text, size_t text_size);

/**
 * @brief Gets the full URI of a URI record.
 * @param[in] record a record of the kind NDEF_RECORD_URI
 * @param[out] uri receives the URI, which is cut off when it doesn't fit
 * @param[in] uri_size the size of the buffer, at least 1
 */
error_t ndef_get_uri(const struct NdefRecord* record, char* uri, size_t uri_size);

/**
 * @brief Gets the network of a Wi-Fi record.
 * @param[in] record a record of the kind NDEF_RECORD_WIFI
 * @param[out] wifi the network
 * @retval ERROR_INVALID_ARGUMENT when the record is damaged or has no network name
 */
error_t ndef_get_wifi(const struct NdefRecord* record, struct NdefWifi* wifi);

/**
 * @brief Creates a message with one text record in English.
 * @param[in] text the text as UTF-8
 * @param[out] message receives the message
 * @param[in] capacity the size of the buffer
 * @param[out] length the length of the message
 * @retval ERROR_BUFFER_OVERFLOW when the message doesn't fit
 */
error_t ndef_create_text(const char* text, uint8_t* message, size_t capacity, size_t* length);

/** @brief Creates a message with one URI record. See ndef_create_text(). */
error_t ndef_create_uri(const char* uri, uint8_t* message, size_t capacity, size_t* length);

/** @brief Creates a message with one Wi-Fi record that phones offer to connect to. See ndef_create_text(). */
error_t ndef_create_wifi(const struct NdefWifi* wifi, uint8_t* message, size_t capacity, size_t* length);

/** @brief Creates a message with one empty record, to erase a tag. See ndef_create_text(). */
error_t ndef_create_empty(uint8_t* message, size_t capacity, size_t* length);

#ifdef __cplusplus
}
#endif
