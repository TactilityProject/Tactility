# 0006. No exceptions and a restricted libstdc++ subset

- Status: Accepted
- Date: 2026-12-01

## Context

Exceptions make control flow unpredictable. Unlike in some other languages, C++ doesn't enforce that an exception is caught: a function doesn't declare what it can throw, and the compiler doesn't check that callers handle it. Catching is easily forgotten, which leads to unstable apps. On ESP32 several libstdc++ facilities also add a lot of flash (about 200 KiB).

## Decision

- Code never throws exceptions. Errors are reported through return types.
- Firmware code does not use `std::format`, `std::stringstream`, file streams, `<iostream>`, `<regex>`, `std::locale` or floating point `std::to_chars`. Use `snprintf()`, `tt::string::format()` and the C file functions.
- `Buildscripts/check-libstdcxx.py` fails the ESP32 build when that code is linked.

## Consequences

- Predictable control flow and a smaller firmware image.
- Error handling is explicit at every call site.
- Some convenient standard library facilities are unavailable.
