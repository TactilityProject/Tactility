// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/device.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The tag technologies. They are bits, so they can be combined in a mask. */
enum NfcTechnology {
    /** ISO 14443-3A at 106 kbit/s, e.g. NTAG, MIFARE and DESFire */
    NFC_TECHNOLOGY_ISO14443A = 1 << 0,
    /** FeliCa (NFC-F) at 212 kbit/s */
    NFC_TECHNOLOGY_FELICA = 1 << 1,
    /** ISO 15693 (NFC-V), e.g. ICODE SLIX */
    NFC_TECHNOLOGY_ISO15693 = 1 << 2,
};

#define NFC_UID_MAX_LENGTH 10

struct NfcTag {
    enum NfcTechnology technology;
    /** The UID in the order that is commonly printed. FeliCa: the IDm. */
    uint8_t uid[NFC_UID_MAX_LENGTH];
    uint8_t uid_length;
    /** ISO 14443A only: the answer to request, in the order of transmission */
    uint8_t atqa[2];
    /** ISO 14443A only: the select acknowledge of the last cascade level */
    uint8_t sak;
};

enum NfcMifareKeyType {
    NFC_MIFARE_KEY_A,
    NFC_MIFARE_KEY_B,
};

#define NFC_MIFARE_KEY_LENGTH 6

/**
 * @brief API for drivers of NFC readers.
 * @note mifare_authenticate() is optional: a driver that can't service it leaves it NULL.
 */
struct NfcApi {
    /** See nfc_get_technologies() */
    error_t (*get_technologies)(struct Device* device, uint32_t* technologies);

    /** See nfc_set_field_enabled() */
    error_t (*set_field_enabled)(struct Device* device, bool enabled);

    /** See nfc_detect() */
    error_t (*detect)(struct Device* device, uint32_t technologies, struct NfcTag* tag);

    /** See nfc_transceive() */
    error_t (*transceive)(struct Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms);

    /** See nfc_type2_write_page() */
    error_t (*type2_write_page)(struct Device* device, uint8_t page, const uint8_t data[4]);

    /** See nfc_mifare_authenticate() */
    error_t (*mifare_authenticate)(struct Device* device, uint8_t block, enum NfcMifareKeyType key_type, const uint8_t key[NFC_MIFARE_KEY_LENGTH]);
};

/**
 * @brief Gets the technologies that the reader supports.
 * @param[in] device the NFC device
 * @param[out] technologies a mask of NfcTechnology
 * @retval ERROR_NONE on success
 */
error_t nfc_get_technologies(struct Device* device, uint32_t* technologies);

/**
 * @brief Turns the RF field on or off. It is off when the device starts.
 * The field powers the tags and uses the most energy of the reader, so turn it off when it isn't needed.
 * @param[in] device the NFC device
 * @param[in] enabled true to turn the field on
 * @retval ERROR_NONE on success
 */
error_t nfc_set_field_enabled(struct Device* device, bool enabled);

/**
 * @brief Looks once for a tag and selects it. Tags that were selected or halted before are found again.
 * It blocks while it looks, typically for less than 100 ms per technology.
 * @param[in] device the NFC device, with its field enabled
 * @param[in] technologies a mask of the NfcTechnology values to look for. Unsupported ones are ignored.
 * @param[out] tag the tag that was selected
 * @retval ERROR_NONE when a tag was selected
 * @retval ERROR_NOT_FOUND when there is no tag
 * @retval ERROR_INVALID_STATE when the field is off, also because an earlier call failed to turn it on again
 */
error_t nfc_detect(struct Device* device, uint32_t technologies, struct NfcTag* tag);

/**
 * @brief Sends a frame to the selected tag and receives its response.
 * The driver adds the checksum to the sent frame, and checks and removes the one of the response.
 * The frames of FeliCa start with their length byte. The frames of ISO 15693 start with the flags byte.
 * An ISO 14443A tag that reports an error, or doesn't know the command, has to be selected again with nfc_detect().
 * @param[in] device the NFC device
 * @param[in] tx_data the frame to send
 * @param[in] tx_length the length of the frame
 * @param[out] rx_data receives the response
 * @param[in] rx_capacity the size of rx_data
 * @param[out] rx_length the length of the response
 * @param[in] timeout_ms how long to wait for the response
 * @retval ERROR_NONE when a valid response was received
 * @retval ERROR_TIMEOUT when the tag didn't respond
 * @retval ERROR_IO when the response is damaged
 * @retval ERROR_BUFFER_OVERFLOW when the response doesn't fit
 * @retval ERROR_INVALID_STATE when no tag is selected
 */
error_t nfc_transceive(struct Device* device, const uint8_t* tx_data, size_t tx_length, uint8_t* rx_data, size_t rx_capacity, size_t* rx_length, uint32_t timeout_ms);

/**
 * @brief Writes a page of 4 bytes to the selected NFC Forum Type 2 tag, e.g. an NTAG.
 * The tag answers with a 4 bit acknowledge, which nfc_transceive() can't receive.
 * @param[in] device the NFC device
 * @param[in] page the page to write
 * @param[in] data the 4 bytes of the page
 * @retval ERROR_NONE when the tag acknowledged the write
 * @retval ERROR_NOT_ALLOWED when the tag refused the write, e.g. because the page is locked
 */
error_t nfc_type2_write_page(struct Device* device, uint8_t page, const uint8_t data[4]);

/**
 * @brief Authenticates a sector of the selected MIFARE Classic tag. Its blocks can then be read with nfc_transceive().
 * A failed authentication deselects the tag: call nfc_detect() before another attempt.
 * @param[in] device the NFC device
 * @param[in] block a block of the sector
 * @param[in] key_type which of the two keys of the sector to use
 * @param[in] key the key
 * @retval ERROR_NONE when the key is right
 * @retval ERROR_NOT_ALLOWED when the key is wrong
 * @retval ERROR_NOT_SUPPORTED when the reader can't talk to MIFARE Classic tags
 */
error_t nfc_mifare_authenticate(struct Device* device, uint8_t block, enum NfcMifareKeyType key_type, const uint8_t key[NFC_MIFARE_KEY_LENGTH]);

extern const struct DeviceType NFC_TYPE;

#ifdef __cplusplus
}
#endif
