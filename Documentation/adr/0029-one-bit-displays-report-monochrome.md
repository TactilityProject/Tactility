# 0029. One-bit displays report MONOCHROME

- Status: Proposed
- Date: 2026-12-13

## Context

The LVGL bridge in `lvgl-module` always rendered `DISPLAY_COLOR_FORMAT_MONOCHROME` displays as whole frames, to avoid working out byte offsets of partial areas in LVGL's packed `LV_COLOR_FORMAT_I1`. E-paper drivers want partial updates, so the black and white panels (`ssd16xx`, `uc8253`) reported `DISPLAY_COLOR_FORMAT_GRAYSCALE8` and cut each pixel to black or white at a fixed level.

That hid what the panel shows. Code that reads the colour format, such as an app that dithers its own images for black and white displays, the font cache that picks 1 bpp fonts and the boot screen, treated these panels as greyscale. Grey shades were rounded instead of dithered, and each pixel took 8 bits in LVGL's buffers instead of 1.

LVGL can render I1 in partial mode. It rounds the columns of every I1 area to whole bytes, and each area's buffer starts with an 8 byte palette. Page-addressed controllers such as the SSD1306 also need the rows of an area in multiples of 8.

Alternatives considered:

- A capability that says a `GRAYSCALE8` display only shows black and white. Every consumer of the colour format would have to check it as well, and LVGL would still render 8 bits per pixel.
- Dithering in the drivers. It changes UI greys and anti-aliased edges, and apps can't draw crisp black and white anymore.

## Decision

Displays that show only black and white report `DISPLAY_COLOR_FORMAT_MONOCHROME`: 1 bit per pixel, row-major, the most significant bit is the leftmost pixel, 1 is white and rows are padded to whole bytes. `GRAYSCALE8` is for panels that show grey levels.

The LVGL bridge renders I1 in partial mode, unless the display reports `DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME`. Areas start and end on multiples of 8 pixels in both directions (the last area may end at the edge of the display), and the bridge removes the palette before it calls `draw_bitmap()`.

## Consequences

- Apps, fonts and the boot screen see the real format of black and white panels.
- Drivers of `MONOCHROME` displays must accept partial areas, or report `DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME`.
- Devices with a black and white display set `font.bitsPerPixel=1`, so the 1 bpp fonts are in the firmware. Without it, the font cache tries to generate them from TTF files.
- LVGL 9.3's `lv_draw_sw_rotate()` doesn't support I1, so software rotation of a `MONOCHROME` display doesn't work yet.
