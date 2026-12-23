# 0042. Full frame displays render in direct mode

- Status: Proposed
- Date: 2026-12-24

## Context

Displays with `DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME` need every `draw_bitmap()` call to cover the whole screen. Two drivers report it today, for different reasons:

- The AXS15231B's QSPI command set has no row-address command, so a sub-region draw desyncs the panel's row counter. Partial updates are broken in the silicon.
- The CO5300 driver reports it when the board sets the `full-frame` property (e.g. ESP-Mosaico): the panel supports address windows, but the board chooses one TE-aligned full-screen transfer per refresh for tear-free presentation.

The LVGL bridge bound both with `LV_DISPLAY_RENDER_MODE_FULL`.

In FULL mode LVGL expands every invalidation to the whole screen (`lv_inv_area()` in `lv_refr.c`), so the entire screen is re-rendered whenever anything changes - even one pixel. On a 320x480 RGB565 panel that is ~40 ms of software rendering plus a full-buffer byte-swap pass per frame, for what is often a few-hundred-pixel change.

DIRECT mode renders only the invalidated areas into the same screen-sized, persistent buffer, while `flush_cb` still receives one call per unjoined area and the present stays one whole frame - exactly what these panels need. LVGL accepts a single screen-sized buffer for DIRECT mode (`lv_display_set_buffers()`), and a rotation change already invalidates the whole screen (`update_resolution()` invalidates the sys layer), so the buffer is fully re-rendered in the new orientation.

One-bit full frame displays (e-paper/OLED) keep FULL mode: their drivers re-pack the whole buffer on every draw and their slow refresh makes render cost irrelevant, so they keep LVGL's whole-screen redraw semantics.

Alternatives considered:

- Keep FULL mode and optimize the render elsewhere. The waste is inherent to re-rendering the whole screen for small changes.
- Render into a small PARTIAL buffer and composite into a second full-frame buffer before presenting. Costs a second full-frame buffer, tile copies, and arrives at the same full-frame transfer.

## Decision

Displays that report `DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME` and are not `I1` render in `LV_DISPLAY_RENDER_MODE_DIRECT` with the single persistent screen-sized draw buffer they already have. `flush_cb` still presents the whole buffer once per refresh (gated on `lv_display_flush_is_last()`), so the driver contract is unchanged: whatever the board's reason for full frame - broken silicon or a tear-free presentation choice - the driver keeps receiving exactly one whole-frame, TE-aligned transfer per refresh. Only what LVGL renders into the buffer changes.

Two consequences handled in the bridge:

- A persistent render buffer starts as uninitialized memory. Until the first refresh presents, an `LV_EVENT_INVALIDATE_AREA` handler expands every invalidation to the whole screen, so the first frame renders every pixel.
- Software byte swap (big endian panels) must swap only the freshly rendered pixels, at their real positions in the buffer, row by row. Unchanged pixels keep the swap applied by earlier frames. In PARTIAL mode the swap stays contiguous over the tile buffer.

## Consequences

- Render and swap cost scale with the dirty area instead of the screen: small UI updates render in a few ms instead of a full-screen pass, and idle CPU use drops accordingly.
- The panel-side transfer is unchanged: these panels still receive one full-frame transfer per refresh, because the chip cannot do partial updates (AXS15231B) or the board wants tear-free full-screen presents (CO5300 boards).
- Drivers that DMA straight from the draw buffer (e.g. the CO5300 with PSRAM DMA direct) are unaffected: the transfer still starts only after the last flush, when every pixel has been rendered, and `draw_bitmap()` still blocks until the transfer completes.
- A display that reports both `REQUIRES_FULL_FRAME` and `REQUIRES_FULL_WIDTH`/`REQUIRES_EVEN_AREA` gets no area-alignment rounding in DIRECT mode; it doesn't need it, because the driver only ever receives whole-frame draws.
- Whole-frame rotation is unchanged: the whole logical frame is rotated into the rotate buffer before presenting, as before.
