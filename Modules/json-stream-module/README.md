# json-stream-module

Streaming JSON parsing and writing with [json-stream](https://github.com/ByteWelder/json-stream) (`Libraries/json-stream`, a git submodule).
It reads and writes JSON from and to memory, a file or any other source or sink through a small buffer, and doesn't allocate memory.

Apps use the C API: include `<json/reader.h>` and `<json/writer.h>`. See the json-stream README for usage and limits.
Firmware code can also use the C++ API (`<json/Reader.hpp>` and `<json/Writer.hpp>`, namespace `json::`).

## License

This module is licensed under the [Apache v2.0](LICENSE-Apache-2.0.md) license.
json-stream is licensed under the Apache v2.0 license (`Libraries/json-stream/LICENSE`, `LICENSE-json-stream.txt` in the SDK).
