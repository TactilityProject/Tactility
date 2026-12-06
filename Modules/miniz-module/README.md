# miniz-module

Deflate and inflate with [miniz](https://github.com/richgel999/miniz) (`Libraries/miniz/miniz`, a git submodule).

Apps include `<miniz.h>`: the low-level `tdefl_*` and `tinfl_*` API's and the zlib-style API under its `mz_` names (`mz_compress()`, `mz_uncompress()`, `mz_crc32()`, `mz_adler32()`, ...).
The zlib names without prefix (`compress`, `crc32`, ...), the file and ZIP archive API's are left out (see `include/miniz_export.h`).
Free a block that miniz allocates (e.g. from `tdefl_compress_mem_to_heap()`) with `mz_free()`.

On ESP32 this replaces the older miniz of the ROM, of which only part of the API is in every chip's ROM.

## License

This module is licensed under the [Apache v2.0](LICENSE-Apache-2.0.md) license.
miniz is licensed under the MIT license (`Libraries/miniz/miniz/LICENSE`, `LICENSE-miniz.txt` in the SDK).
