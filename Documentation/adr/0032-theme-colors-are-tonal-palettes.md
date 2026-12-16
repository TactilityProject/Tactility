# 0032. Theme colors are tonal palettes of the seed colors

- Status: Proposed
- Date: 2026-12-15

## Context

The material theme had a fixed dark background colour, light surfaces that were tinted by mixing the primary colour in RGB, and an optional surface colour setting with its own rules for every surface tone. Dark and light mode followed different rules, and the contrast between cards, containers and the background was inconsistent.

Mixing in RGB gives a tint whose strength and hue depend on the primary colour: blues and cyans have almost as much green as blue, so their tints look green, especially after the RGB565 conversion of most displays. Material 3 avoids this with a perceptual colour space (HCT): surfaces are neutral tones with the hue of the seed colour and a fixed low chroma. The accent colours were also RGB mixes with white or black, so their contrast and hue depended on the seed colour. Porting HCT takes about 1000 lines. Oklch gives a nearly equal result in about 120 lines.

## Decision

The surfaces of the material theme are neutral tones derived from the primary colour, in both modes.

- Every surface role (surface, the five container tones, outlines, the on-surface and inverse tones) has a grey tone per mode, and gets the hue of the primary colour at a fixed Oklch chroma (`lvgl_theme_neutral_tone()` in `Modules/lvgl-module/source/theme_tone.c`). The outline and variant tones get twice the chroma.
- The chroma is the theme setting `surface_tint` (thousandths of Oklch chroma), chosen by the user as a surface tint level in Appearance settings (low, medium, high). There is no separate surface or background colour.
- The low container tone is the background of apps, the launcher and the system bars. Cards are lighter than it in both modes (Material 3 elevated cards): they use the middle container tone in dark mode and the lowest (white) in light mode. The high and highest container tones, for widgets on cards, contrast with the card: they are lighter than it in dark mode. In light mode they are darker than it, at about the tone of the background (92). The lowest tone is the only container that is darker than the background, in dark mode.
- The statusbar strip at the side of the display has a role of its own (tone 84 in light mode, 20 in dark). Its contrast with the background is about 1.2 in both modes, darker than it in light mode and lighter in dark mode.
- The accent roles are tones of the seed colours (primary, secondary, error) with their hue and chroma, at the tones of Material 3: the colour 40 (light) or 80 (dark), the colour on it 100 or 20, its container 90 or 30 and the colour on the container 10 or 90 (`lvgl_theme_palette_tone()`). The chroma is reduced where the tone is out of gamut. The contrast of text on these roles then is nearly the same for every seed colour: the CIE L* of a strong colour differs up to about 3.5 from its tone, because the Oklab lightness of a grey with that tone is used.
- `lv_theme_get_color_primary()` and `lv_theme_get_color_secondary()` return the primary and secondary role for the current mode, not the seed colours, so widgets can use them for text and icons on a surface. The seed colours are in `lvgl_theme_get_settings()`.
- LSS calls C functions that are declared with `@function <name>: "<C prototype>";`, for computations that the style sheet language can't express.

## Consequences

- Dark and light mode follow the same rules, and a primary colour tints the surfaces equally strongly whatever its hue.
- New surface roles use `neutral-tone()` with a grey tone per mode, and new accent roles use `palette-tone()` with a tone per mode, instead of a fixed colour or an RGB mix.
- The theme calls the tone function when the theme loads, for about 30 colours. Floating point maths there is acceptable, but the function must not be used for colours that are computed per widget.
- A saved surface colour and its tint level from older settings are ignored.
