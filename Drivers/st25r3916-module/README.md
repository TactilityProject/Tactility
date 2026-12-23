# ST25R3916 driver module

Kernel driver for the STMicroelectronics ST25R3916 NFC reader on SPI or I2C. It registers an `nfc` device (see
`<tactility/drivers/nfc.h>`) that supports ISO 14443A (106 kbit/s, including MIFARE Classic), FeliCa (212 kbit/s) and ISO 15693
tags.

## SPI

The device is a child of an SPI controller. The chip-select line comes from the parent's `cs-gpios` entry matching the
node's unit address. The `reg` property must match that unit address (checked at device start).

Example (LilyGO T-Lora Pager):

```dts
spi0 {
    compatible = "espressif,esp32-spi";
    /* ... */

    nfc@3 {
        compatible = "st,st25r3916";
        reg = <3>;
        pin-irq = <&gpio0 5 GPIO_FLAG_NONE>;
        pin-enable = <&xl9555 5 GPIO_FLAG_NONE>;
    };
};
```

## I2C and Grove ports

No board uses this yet, and it hasn't been tested on hardware.

A reader on an I2C bus has the compatible string `st,st25r3916-i2c`:

```dts
nfc {
    compatible = "st,st25r3916-i2c";
    reg = <0x50>;
};
```

The driver has no interrupt line there, so it polls the interrupt registers while it waits for a tag. The bus is
checked every second: the device starts when the reader is connected, and stops when it is disconnected.

Boards with a Grove port don't need a devicetree node. The module adds the device to every Grove port in I2C mode, so
an M5Stack Unit NFC works when it is plugged in. Add `Drivers/st25r3916-module` to the `module.yaml` of the board.

## Notes

- On SPI, `pin-irq` is polled while the driver waits for a tag, so it can't be a pin of a slow GPIO expander.
- `pin-enable` powers the reader for as long as the device is started. The oscillator and the RF field only run while
  the field is enabled.
- Starting the device reads the identity register, so an absent chip fails at device start. The driver measures the
  supply voltage to configure the chip for 3.3 V or 5 V.
- When several ISO 14443A tags are in the field, one of them is selected.
- The driver encrypts the frames for MIFARE Classic tags, as the chip can't do that. After
  `nfc_mifare_authenticate()` succeeds, `nfc_transceive()` can read blocks (0x30).
- Requests are limited to 124 bytes. The antenna tuning and receiver settings are fixed.

License: [Apache v2.0](LICENSE-Apache-2.0.md)
