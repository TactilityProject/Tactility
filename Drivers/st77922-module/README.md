# ST77922

Drivers for the Sitronix `ST77922` touch and display driver (TDDI):

- `sitronix,st77922`: the display panel over QSPI, with the `esp_lcd_st77922` component.
- `sitronix,st77922-touch`: the integrated capacitive touch controller over I2C.

The panel needs column addresses that start and end on a 4 pixel boundary. The display driver keeps
a full-screen shadow of the panel content in PSRAM to widen unaligned draw regions. The shadow is
updated while the DMA sends the same pixels.

At the panel's 80 MHz QSPI clock, the ESP32-S3 SPI DMA can't read pixels from PSRAM fast enough.
Aligned draws from internal DMA memory are sent directly. Other draws go through two small internal
buffers, which take turns: one is filled while the other is sent.

The address window of a transfer extends to the bottom of the screen. A draw that starts right below
the previous one, with the same columns, continues with "memory write continue" (RAMWRC) instead of
setting a new window. Banded rendering sends a frame with one window this way.

The panel initialization sequence is the one of the LCDWiki ES3C35P.

License: [Apache v2.0](LICENSE-Apache-2.0.md)
