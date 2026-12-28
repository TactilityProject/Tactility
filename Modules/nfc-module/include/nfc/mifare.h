// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <tactility/drivers/nfc.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NFC_MIFARE_BLOCK_LENGTH 16
/** The last 8 sectors of a MIFARE Classic 4K tag have this many blocks, the others have 4 */
#define NFC_MIFARE_SECTOR_MAX_BLOCKS 16

/** The content of a sector of a MIFARE Classic tag */
struct NfcMifareSector {
    /** The address of the first block on the tag */
    uint8_t first_block;
    /** The last block holds the keys and the access rights. The keys that can't be read are zeros. */
    uint8_t block_count;
    /** Bit n is set when block n of the sector was read */
    uint16_t blocks_read;
    /** The key that opened the sector */
    enum NfcMifareKeyType key_type;
    uint8_t key[NFC_MIFARE_KEY_LENGTH];
    uint8_t data[NFC_MIFARE_SECTOR_MAX_BLOCKS][NFC_MIFARE_BLOCK_LENGTH];
};

/** @return the number of sectors of a tag, or 0 when it isn't a MIFARE Classic tag */
uint8_t nfc_mifare_get_sector_count(const struct NfcTag* tag);

/**
 * @brief Reads a sector of a MIFARE Classic tag with the well-known keys of tags that weren't given their own.
 * It selects the tag again after a wrong key, so other tags must not be near the reader.
 * @param[in] device the NFC device that detected the tag
 * @param[in] tag the tag, which has to be selected
 * @param[in] sector the sector to read
 * @param[out] content the blocks that could be read. Also valid with ERROR_NOT_ALLOWED, without any data.
 * @retval ERROR_NONE when at least one block was read
 * @retval ERROR_NOT_ALLOWED when the sector has other keys, or no block can be read with the ones that fit
 * @retval ERROR_TIMEOUT when the tag is gone
 * @retval ERROR_NOT_SUPPORTED when the tag isn't a MIFARE Classic tag, or the reader can't read these
 * @retval ERROR_INVALID_ARGUMENT when the tag doesn't have the sector
 */
error_t nfc_mifare_read_sector(struct Device* device, const struct NfcTag* tag, uint8_t sector, struct NfcMifareSector* content);

#ifdef __cplusplus
}
#endif
