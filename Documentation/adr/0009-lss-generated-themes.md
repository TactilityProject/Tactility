# 0009. LSS-generated themes

- Status: Accepted
- Date: 2026-12-01

## Context

LVGL themes in C are verbose, and the material and monochrome variants must stay consistent.

## Decision

Themes are defined in LVGL Style Sheets in `Modules/lvgl-module/themes/*.lss` and compiled to C by the LSS tool, a git submodule.

- The generated `lv_theme_material*.c/.h` files are never edited directly.
- `material.lss` and `material_mono.lss` change together, followed by regeneration.
- Apps use the theme's tokens and never hard-code properties that the theme defines, such as colors and paddings.

## Consequences

- Styles are defined once and attached to widget types, which keeps the variants in sync.
- Apps follow the theme and its variants, without changes in the apps.
- Theme changes need the compiler (`pip install lark`) and a regeneration step.
