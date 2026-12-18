# 0034. Displays report area alignment as capabilities

- Status: Proposed
- Date: 2026-12-18

## Context

LVGL renders in partial mode by default and passes each changed area to `draw_bitmap()`. Some panels don't accept every area:

- The CO5300 needs an even start address and an even span for the columns and the rows (datasheet 7.5.21 CASET and 7.5.22 RASET).
- Some CO5300 panels (e.g. the LilyGO T-Watch Ultra) show a sheared image when an area is narrower than the panel.

The only option was `DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME`, which redraws the whole screen for every change. Boards that wanted partial updates rounded the areas themselves, with a link-time wrapper of `lv_display_set_flush_cb()` that attached an `LV_EVENT_INVALIDATE_AREA` handler. That handler applied to every display of the board, and had to guess which events were LVGL's probe of the buffer height.

LVGL sends `LV_EVENT_INVALIDATE_AREA` for every area it invalidates, and for the probe in `get_max_row()`, which only compares the height of the area. The LVGL bridge already rounds the rows of I1 areas to multiples of 8 this way (ADR 0029).

At a rotation of 90 or 270 degrees a panel row is a logical column. An area that spans the full panel width then spans the full logical height. LVGL splits areas into bands of rows, never columns, so it can only render such an area when the draw buffer holds the whole screen.

Alternatives considered:

- An alignment value in `DisplayApi`. The requirements depend on the configuration of the device (the CO5300 `full-frame` property), which `has_capability()` already covers.
- Rounding in the drivers. The driver gets a packed buffer of the area. Growing the area would need pixels that LVGL didn't render.
- Rounding in board code. Every board with such a panel would repeat it.

## Decision

Display drivers report the areas that `draw_bitmap()` accepts as capabilities:

- `DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH`: areas span the full width of the panel.
- `DISPLAY_CAPABILITY_REQUIRES_EVEN_AREA`: areas start and end (exclusive) on even coordinates in both directions. The resolution and the gap of the panel are even, so this holds for every rotation and mirroring.

The LVGL bridge rounds the invalidated areas in partial mode with an `LV_EVENT_INVALIDATE_AREA` handler. Full width areas become the whole screen at 90 and 270 degrees. Displays with `DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH` get a full height draw buffer, whatever `lvgl.drawBufferLines` is.

The CO5300 driver reports `DISPLAY_CAPABILITY_REQUIRES_EVEN_AREA`, and `DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH` when it doesn't use `full-frame`. It rejects areas with odd coordinates.

## Consequences

- Boards with these panels need no board code to round areas.
- A full width display uses as much draw buffer memory as a full frame display. At 90 and 270 degrees every change redraws the whole screen.
- Code that calls `draw_bitmap()` without LVGL (e.g. the terminal and the boot screen) must respect the capabilities. The terminal draws full frames when a display reports one of them.
