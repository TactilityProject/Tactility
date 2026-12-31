// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/** User-configurable theme settings */
typedef struct {
    bool is_dark;
    /** Use the monochrome theme, also on colour displays. Monochrome and greyscale displays always use it. */
    bool is_mono;
    /** Slow-refresh displays (e.g. e-paper) never show animations */
    bool animations_enabled;
    lv_color_t color_primary;
    lv_color_t color_secondary;
    lv_color_t color_error;
    /** Padding and gaps from 0 (compact) to 100 (regular) */
    uint8_t spacing;
    /** Control sizes, corner radii, borders and launcher icons from 0 (compact) to 100 (regular). Above 100, it is a percentage of the regular size. */
    uint8_t size;
    /** How strongly the primary colour tints the surfaces (backgrounds, cards), in thousandths of Oklch chroma. Not used by the monochrome theme. */
    uint8_t surface_tint;
} LvglThemeSettings;

/**
 * @brief Gets the theme settings, or the defaults when no settings were set.
 * @param[out] settings the current theme settings
 */
void lvgl_theme_get_settings(LvglThemeSettings* settings);

/**
 * @brief Gets the default theme settings for this device.
 * @param[out] settings the default theme settings
 */
void lvgl_theme_get_default_settings(LvglThemeSettings* settings);

/**
 * @brief The colour with the hue and chroma of a colour at a tone, like the tonal palettes of Material 3.
 * @param[in] source the colour that gives the hue and chroma
 * @param[in] tone the lightness from 0 (black) to 100 (white)
 */
lv_color_t lvgl_theme_palette_tone(lv_color_t source, int32_t tone);

/**
 * @brief Overrides the compile-time default UI density, for devices that only know it at runtime.
 * Call before the theme settings are read.
 * @param[in] spacing 0 (compact) to 100 (regular)
 * @param[in] size 0 (compact) to 100 (regular)
 */
void lvgl_theme_set_default_density(uint8_t spacing, uint8_t size);

/**
 * @brief Overrides the compile-time default font size, for devices that only know it at runtime.
 * @param[in] size the default font size in pixels, or 0 to use the compile-time default
 */
void lvgl_theme_set_default_font_size(uint16_t size);

/** @return the default font size in pixels that was set at runtime, or 0 when the compile-time default applies */
uint16_t lvgl_theme_get_default_font_size(void);

/**
 * @brief Overrides the compile-time scales of the launcher's icon size and spacing, for devices that only know them at runtime.
 * @param[in] icon_size_percent 100 for the default icon size
 * @param[in] icon_spacing_percent 100 for the default spacing between the icons
 */
void lvgl_theme_set_launcher_scales(uint16_t icon_size_percent, uint16_t icon_spacing_percent);

/** @return the scale of the launcher's icon size in percent, 100 for the default size */
uint16_t lvgl_theme_get_launcher_icon_size_scale(void);

/** @return the scale of the spacing between the launcher's icons in percent, 100 for the default spacing */
uint16_t lvgl_theme_get_launcher_icon_spacing_scale(void);

/**
 * @brief Checks whether the active theme is the monochrome theme: on monochrome and greyscale displays, or when selected in the settings.
 * @return true when the monochrome theme is active
 */
bool lvgl_theme_is_mono(void);

/**
 * @brief Gets the spacing of the theme settings: padding and gaps.
 * The device's default is defined by the UI density in its `device.properties`.
 * @return 0 (compact) to 100 (regular)
 */
uint8_t lvgl_theme_get_spacing(void);

/**
 * @brief Gets the size of the theme settings: control sizes, corner radii, borders and launcher icons.
 * The device's default is defined by the UI density in its `device.properties`.
 * @return 0 (compact) to 100 (regular), or a percentage of the regular size above 100
 */
uint8_t lvgl_theme_get_size(void);

/**
 * @brief Interpolates between a compact and a regular value. Above 100 percent, the regular value is scaled up.
 * @param[in] compact the value at 0
 * @param[in] regular the value at 100
 * @param[in] percent 0 or more, e.g. from lvgl_theme_get_spacing() or lvgl_theme_get_size()
 */
static inline int32_t lvgl_theme_lerp(int32_t compact, int32_t regular, uint8_t percent) {
    if (percent > 100) {
        return (int32_t)((int64_t)regular * percent / 100);
    }
    return (int32_t)(compact + ((int64_t)regular - compact) * percent / 100);
}

/**
 * @brief Sets the theme settings. They are used for displays that are added afterwards, e.g. when LVGL (re)starts.
 * @param[in] settings the theme settings
 */
void lvgl_theme_set_settings(const LvglThemeSettings* settings);

#ifdef __cplusplus
}
#endif
