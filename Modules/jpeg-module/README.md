# jpeg-module

JPEG decoding, usable with and without LVGL.

Include `<jpeg/jpeg.h>`. `jpeg_decode()` and `jpeg_decode_file()` decode a whole image into a `PixelBuffer` (release it with `pixel_buffer_free()`). `jpeg_decode_blocks()` and `jpeg_decode_file_blocks()` pass the image to a callback in blocks of at most 16x16 pixels, using a few KB of memory.

Images can be scaled down by 2, 4 or 8 while decoding. Only baseline JPEG images are supported, progressive images are not.

On chips with a hardware JPEG codec (ESP32-P4, ESP32-S31), whole images are decoded in hardware when they aren't scaled and the format is `RGB565`, `RGB565_SWAPPED` or `RGB888`. Everything else uses [TJpgDec](http://elm-chan.org/fsw/tjpgd/).

## Modified TJpgDec

`source/tjpgd/` holds a modified copy of TJpgDec R0.03, not the original. The changes are listed at the top of `tjpgd.c`:

- Fill bytes (`0xFF`) before a marker are skipped.
- The SOF0, SOS and DRI segments are checked for their minimum length.
- AC symbols with a category above 10 are rejected.
- Each component uses the DC and AC Huffman tables that the scan header selects.
- `tjpgdcnf.h` is our own configuration, which renames `jd_prepare()` and `jd_decomp()` so they don't clash with other copies of TJpgDec.

## License

This module is licensed under the [Apache v2.0](LICENSE-Apache-2.0.md) license.
TJpgDec is licensed under its own [license](LICENSE-tjpgd.txt).
The enhanced pipeline sources under `source/enhanced/` are adapted from
[esp-devkit](https://github.com/Hiroki-Kawakami/esp-devkit) and licensed under MIT
(see [LICENSE-esp-devkit.txt](LICENSE-esp-devkit.txt)).
