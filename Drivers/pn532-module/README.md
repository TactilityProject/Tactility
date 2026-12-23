# PN532 driver module

Kernel driver for the NXP PN532 NFC reader on I2C. It registers an `nfc` device (see `<tactility/drivers/nfc.h>`)
that supports ISO 14443A (NTAG, MIFARE) and FeliCa (212 kbit/s) tags. The PN532 can't read ISO 15693 tags.

Example (LilyGO T-Embed CC1101):

```dts
i2c0 {
    compatible = "espressif,esp32-i2c-master";
    /* ... */

    nfc {
        compatible = "nxp,pn532";
        reg = <0x24>;
        pin-irq = <&gpio0 17 GPIO_FLAG_NONE>;
        pin-reset = <&gpio0 45 GPIO_FLAG_NONE>;
    };
};
```

Notes:

- `pin-irq` is required. The driver polls it to know when a response is ready, so the I2C bus stays free for other
  devices while the PN532 looks for a tag.
- With `pin-reset`, the PN532 is powered down while the RF field is off. Without it, only the field is turned off.
- Starting the device reads the firmware version, so an absent chip fails at device start.
- `nfc_transceive()` sends raw frames. After `nfc_mifare_authenticate()` succeeds, the PN532 encrypts them and only
  accepts the commands that it knows, such as the MIFARE read (0x30) and write (0xA0) commands.
- Requests are limited to 252 bytes and responses to 253 bytes.

License: [Apache v2.0](LICENSE-Apache-2.0.md)
