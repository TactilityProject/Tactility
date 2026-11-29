#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace tt::settings::appearance {

enum class ThemeMode {
    /** Light or dark, as configured for the device */
    DeviceDefault,
    Light,
    Dark
};

/** The steps of the spacing and size sliders, in percent */
constexpr uint8_t DENSITY_STEP = 20;

struct AppearanceSettings {
    /** Default text font size in pixels, or 0 for the device's default size */
    uint16_t fontSize = 0;
    /** TrueType font for regular text, or empty for the system font */
    std::string regularFontPath;
    /** TrueType font for monospace text, or empty for the system font */
    std::string monoFontPath;
    ThemeMode themeMode = ThemeMode::DeviceDefault;
    /** Use the monochrome theme, also on colour displays */
    bool monoTheme = false;
    /** Padding and gaps from 0 (compact) to 100 (regular), or empty for the device's default */
    std::optional<uint8_t> spacing;
    /** Control sizes, corner radii and borders from 0 (compact) to 100 (regular), or empty for the device's default */
    std::optional<uint8_t> size;
    bool animationsEnabled = true;
    /** Theme colours as 0xRRGGBB, or empty for the theme's default colour */
    std::optional<uint32_t> primaryColor;
    std::optional<uint32_t> secondaryColor;
    std::optional<uint32_t> errorColor;
    /** Surface (screen background) colour as 0xRRGGBB, or empty for the theme's own surface. See getSurfaceColor(). */
    std::optional<uint32_t> surfaceColor;
    /** How strongly surfaceColor shows, from 0 (low) to SURFACE_TINT_LEVEL_COUNT - 1 (high) */
    uint8_t surfaceTintLevel = 1;

    bool operator==(const AppearanceSettings&) const = default;
};

constexpr uint8_t SURFACE_TINT_LEVEL_COUNT = 3;

/**
 * Mixes the surface colour into black (dark themes) or white (light themes), so the theme's text stays readable on it.
 * @return the colour that the theme uses as its surface, as 0xRRGGBB
 */
uint32_t getSurfaceColor(uint32_t color, uint8_t tintLevel, bool isDark);

bool load(AppearanceSettings& settings);

AppearanceSettings loadOrGetDefault();

/**
 * Loads the settings, or the defaults when they were never saved.
 * @return false when the saved settings can't be read, which is different from settings that were never saved
 */
bool loadOrGetDefaultIfMissing(AppearanceSettings& settings);

bool save(const AppearanceSettings& settings);

}
