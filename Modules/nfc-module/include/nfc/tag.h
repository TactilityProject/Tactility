// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/drivers/nfc.h>

#ifdef __cplusplus
extern "C" {
#endif

/** No NDEF message on the supported tags is longer than this */
#define NFC_TAG_NDEF_MAX_LENGTH 1024

struct NfcTagInfo {
    /** The product, or the family when the product can't be told. It isn't translated. */
    const char* name;
    /** Whether the tag can hold NDEF messages that this module can access */
    bool supports_ndef;
    /** Whether the tag allows writing NDEF messages */
    bool writable;
    /** The longest NDEF message that fits, or 0 */
    size_t capacity;
};

/**
 * @brief Finds out what a tag is.
 * It may select the tag again, so other tags must not be near the reader.
 * @param[in] device the NFC device that detected the tag
 * @param[in] tag the tag, which has to be selected
 * @param[out] info what is known about the tag
 * @retval ERROR_NONE on success, also for tags without NDEF support
 * @retval ERROR_TIMEOUT when the tag is gone
 */
error_t nfc_tag_get_info(struct Device* device, const struct NfcTag* tag, struct NfcTagInfo* info);

/**
 * @brief Reads the NDEF message of a tag.
 * @param[in] device the NFC device that detected the tag
 * @param[in] tag the tag, which has to be selected
 * @param[out] message receives the message
 * @param[in] capacity the size of the buffer
 * @param[out] length the length of the message
 * @retval ERROR_NONE when the message was read
 * @retval ERROR_NOT_FOUND when the tag is formatted, but has no message
 * @retval ERROR_NOT_SUPPORTED when the tag isn't formatted for NDEF, or is of a type or has a memory layout that isn't supported
 * @retval ERROR_BUFFER_OVERFLOW when the message doesn't fit
 */
error_t nfc_tag_read_ndef(struct Device* device, const struct NfcTag* tag, uint8_t* message, size_t capacity, size_t* length);

/**
 * @brief Replaces the NDEF message of a tag. An empty ISO 15693 tag is formatted first.
 * After an error, the tag has the old message, an empty one or the new one, but never a part of a message.
 * @param[in] device the NFC device that detected the tag
 * @param[in] tag the tag, which has to be selected
 * @param[in] message the message
 * @param[in] length the length of the message
 * @retval ERROR_NONE when the message was written
 * @retval ERROR_NOT_SUPPORTED when the tag isn't formatted for NDEF, or is of a type or has a memory layout that isn't supported
 * @retval ERROR_NOT_ALLOWED when the tag is read-only
 * @retval ERROR_BUFFER_OVERFLOW when the message doesn't fit on the tag
 */
error_t nfc_tag_write_ndef(struct Device* device, const struct NfcTag* tag, const uint8_t* message, size_t length);

#ifdef __cplusplus
}
#endif
