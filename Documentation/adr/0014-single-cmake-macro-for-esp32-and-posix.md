# 0014. One CMake macro for ESP32 and POSIX

- Status: Accepted
- Date: 2026-12-01

## Context

The project runs on ESP32 devices and in a desktop simulator, and the same modules should build for both.

## Decision

`tactility_add_module()` (`Buildscripts/module.cmake`) wraps ESP-IDF's `idf_component_register` on ESP32 and a standard `add_library` on POSIX. Platform-specific code lives in `Platforms/platform-esp32/` and `Platforms/platform-posix/`.

## Consequences

- The simulator and the Doctest tests build from the same sources, so development and testing need no hardware.
- Shared code needs `#ifdef ESP_PLATFORM` where the platforms differ.
