# NFC module

Reads and writes the data on NFC tags, on top of the NFC devices of the kernel (`<tactility/drivers/nfc.h>`).

- `<nfc/ndef.h>` reads and creates NDEF messages with text, URI and Wi-Fi records.
- `<nfc/tag.h>` identifies tags and reads and writes their NDEF message.
- `<nfc/mifare.h>` reads the sectors of MIFARE Classic tags with well-known keys.

| Tags                                          | Identify | NDEF |
|-----------------------------------------------|----------|------|
| NFC Forum Type 2 (NTAG21x, MIFARE Ultralight) | Yes      | Yes  |
| NFC Forum Type 5 (ISO 15693, e.g. ICODE)      | Yes      | Yes, with blocks of 4 bytes and up to 256 blocks |
| MIFARE Classic                                | Yes      | No, only the raw data of sectors |
| FeliCa, ISO 14443-4                           | Yes      | No   |

Example:

```c
struct NfcTag tag;
nfc_set_field_enabled(device, true);
if (nfc_detect(device, NFC_TECHNOLOGY_ISO14443A | NFC_TECHNOLOGY_ISO15693, &tag) == ERROR_NONE) {
    uint8_t message[NFC_TAG_NDEF_MAX_LENGTH];
    size_t length;
    if (nfc_tag_read_ndef(device, &tag, message, sizeof(message), &length) == ERROR_NONE) {
        struct NdefRecord record;
        size_t offset = 0;
        while (ndef_read_record(message, length, &offset, &record) == ERROR_NONE) {
            // ...
        }
    }
}
nfc_set_field_enabled(device, false);
```

License: [Apache v2.0](LICENSE-Apache-2.0.md)
