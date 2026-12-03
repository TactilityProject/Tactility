# nanopb-module

Protocol Buffers encoding and decoding with [nanopb](https://github.com/nanopb/nanopb) (`Libraries/nanopb`, a git submodule).
It uses nanopb's default configuration and doesn't allocate memory.

Include `<pb_encode.h>` and `<pb_decode.h>`, and generate the code of your `.proto` files with the generator of the same
nanopb version (`Libraries/nanopb/generator/nanopb_generator.py`).

## License

This module is licensed under the [Apache v2.0](LICENSE-Apache-2.0.md) license.
nanopb is licensed under the zlib license (`Libraries/nanopb/LICENSE.txt`, `LICENSE-nanopb.txt` in the SDK).
