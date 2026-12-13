# 0030. Firmware optimized for size, with a debug option

- Status: Proposed
- Date: 2026-12-13

## Context

Devices with more than 4MB of flash were built with ESP-IDF's default optimization for debugging (`-Og`), and ESP32-S3 devices with the default 16 kB instruction cache. The firmware runs about 4MB of code from flash, and LVGL's rendering and layout code doesn't fit in that cache.

On the T-Deck Plus (320x240, 16 line draw buffer) a full screen took 150 to 175 ms to render, so the launcher showed the screen being drawn from top to bottom when it switched between apps and settings. Measured with the launcher switching modes, steady state:

| Optimization | Instruction / data cache | Frame (apps / settings) | Free internal heap |
|--------------|--------------------------|-------------------------|--------------------|
| `-Og`        | 16 / 32 kB               | 150 / 173 ms            | not measured       |
| `-Os`        | 16 / 32 kB               | 128 / 147 ms            | 172.8 kB           |
| `-Os`        | 16 / 64 kB               | 126 / 144 ms            | 140.4 kB           |
| `-Os`        | 32 / 32 kB               | 94 / 100 ms             | 156.5 kB           |
| `-Os`        | 32 / 64 kB               | 93 / 97 ms              | 124.6 kB           |

`-O2` doesn't build: it raises warnings in third-party code that `-Werror` turns into errors.

## Decision

- `device.py` optimizes the firmware for size (`-Os`) for all devices.
- `device.py --debug` optimizes for debugging (`-Og`) and enables runtime checks: stack protection (`STRONG`), comprehensive heap poisoning and the LVGL `NULL` and `OBJ` asserts. Devices with 4MB of flash keep `-Os`, because the firmware doesn't fit otherwise.
- ESP32-S3 devices use a 32 kB instruction cache. The data cache stays at 32 kB: 64 kB costs another 32 kB of internal RAM without a measurable gain.

## Consequences

- LVGL renders and lays out screens about 40% faster than before on ESP32-S3 devices.
- ESP32-S3 devices have 16 kB less internal heap. This matters most on devices without PSRAM (`generic-esp32s3`).
- Release builds are harder to debug: variables are optimized out and backtraces are less precise. Debugging needs a `--debug` build.
- Debug builds are slower and must not be used to measure performance.
- Debug settings must not change the layout of public structs, or apps built with the SDK break on debug firmware. For this reason the LVGL `STYLE` assert stays off: it adds a field to `lv_style_t`.
