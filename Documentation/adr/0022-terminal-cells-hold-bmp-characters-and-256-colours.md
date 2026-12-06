# 0022. Terminal cells hold BMP characters and 256 colours

- Status: Accepted
- Date: 2026-12-05

## Context

The Terminal app keeps its screen as a grid of cells (`vterm_cell_t`). The active screen is in internal RAM, and copies of it live in the scrollback history, the alternate screen and the renderer's shadow grid. On a 128x37 grid every byte per cell costs about 4.7KB per copy, and internal RAM is scarce on devices without PSRAM.

A cell used to hold one ASCII character and a 16 colour attribute in 2 bytes. Programs print UTF-8 (box drawing, Latin-1, block elements) and use 256 colour and truecolor escape sequences, which showed as blanks and default colours.

Alternatives considered:

- A 21-bit codepoint with 8 colour bits, to also store emoji and other characters outside the Basic Multilingual Plane (BMP). The terminal font has no glyphs for them, and wide characters (2 cells) aren't supported, so they couldn't be drawn correctly anyway.
- 6 or 8 byte cells with 24-bit colours. Truecolor can't be shown in full on most panels (RGB565) and doubles the memory of every copy of the grid.

## Decision

A cell stays 4 bytes: a 16-bit codepoint and a 16-bit colour attribute.

- The codepoint is limited to the BMP (U+0000 to U+FFFF). Characters outside it, such as emoji, are stored as U+FFFD. Emoji are not supported in the terminal.
- The attribute holds an 8-bit foreground and an 8-bit background index of the 256 colour palette (`VTERM_ATTR()`). Indices 0-15 are the configurable palette, 16-231 the xterm colour cube and 232-255 the grey ramp (`vterm_palette_colour()`).
- Truecolor escape sequences are mapped to the closest index of the cube or the grey ramp.

## Consequences

- Text in any BMP script is stored, and is drawn when the terminal font has a glyph for it. Characters without a glyph are drawn as an empty box.
- 256 colour programs show their colours. Truecolor is approximated.
- Emoji and other characters outside the BMP show as U+FFFD. Supporting them needs a wider codepoint, wide (2 cell) characters and a font with their glyphs.
- There are no bits left for text attributes such as underline, italic or dim. Adding them means a larger cell or fewer colour bits.
