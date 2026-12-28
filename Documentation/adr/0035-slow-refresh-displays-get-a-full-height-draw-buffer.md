# 0035. Slow refresh displays get a full height draw buffer in external RAM

- Status: Proposed
- Date: 2026-12-18

## Context

LVGL renders into a draw buffer of a tenth of the screen height by default (`lvgl.drawBufferLines=0`), so a full redraw reaches the display driver as about 10 strips, one `draw_bitmap()` call each.

Drivers of `DISPLAY_CAPABILITY_SLOW_REFRESH` displays (e-paper) copy the strips into their own buffer and update the panel from a task. A panel update takes hundreds of milliseconds and is visible, so they combine strips that arrive close together into one update: the update starts a short time after the first strip (e.g. 30 ms in `uc8253`). When LVGL takes longer than that to render the remaining strips, the update starts with only the top of the new frame. The rest follows in a second update, so the screen changes in two visible steps and takes twice as long.

Rendering in strips also walks the widget tree once per strip, which makes full screen redraws such as scrolling slower.

A full height buffer costs one frame of memory: about 8 KB for a 384x168 one bit panel, 384 KB for an 800x480 and 518 KB for a 960x540 greyscale panel. That only fits in external RAM (PSRAM). Draw buffers are in DMA-capable internal RAM by default, because many drivers DMA from them. The drivers of slow refresh displays copy the pixels into their own buffer instead, so their draw buffers can be in external RAM.

Alternatives considered:

- A longer delay in the drivers. It adds latency to every update, and still fails when rendering is slower than the delay.
- Setting `lvgl.drawBufferLines` and `lvgl.preferExternalRam` on every e-paper board. It's easy to forget for a new board, and the reason is the display type, not the board.
- A buffer height in the devicetree. The devicetree describes hardware, not LVGL settings.

## Decision

Drivers of `DISPLAY_CAPABILITY_SLOW_REFRESH` displays never DMA from the buffer that `draw_bitmap()` gets.

When the device has external RAM, `lvgl-module` puts the draw buffer of a slow refresh display there and makes it the full screen height. Other displays keep a tenth of the screen height in DMA-capable internal RAM.

`lvgl.preferExternalRam` in `device.properties` overrides the RAM for all displays of a board, and `lvgl.drawBufferLines` overrides the height. A full height buffer needs external RAM, so a slow refresh display with its buffer in internal RAM keeps a tenth of the screen height.

## Consequences

- A redraw reaches the driver in one `draw_bitmap()` call, so the panel updates once.
- E-paper boards use one frame of PSRAM for the draw buffer, without settings in `device.properties`.
- An e-paper board without PSRAM, or with `lvgl.preferExternalRam=false`, keeps the small buffer and can still update in parts. It can set `lvgl.drawBufferLines` if it has the memory.
- A new driver that reports `DISPLAY_CAPABILITY_SLOW_REFRESH` and DMAs from the draw buffer breaks, so it must copy the pixels.
- `lvgl.preferExternalRam` is a choice of three in Kconfig: per display (when absent), external or internal RAM.
