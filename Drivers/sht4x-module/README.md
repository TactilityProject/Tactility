# SHT4x I2C Driver

A driver for the Sensirion `SHT40`/`SHT41`/`SHT45` temperature and humidity sensors.
Apps read it with `sht4x_read()` (see `include/drivers/sht4x.h`), which is exported as a
module symbol.

The measurement uses the high-precision command (`0xFD`), which takes up to 10 ms. Each
data word is protected by a CRC-8 with polynomial `0x31`; a checksum failure is reported as
`ERROR_INVALID_STATE`.

See https://sensirion.com/products/catalog/SHT40

License: [Apache v2.0](LICENSE-Apache-2.0.md)
