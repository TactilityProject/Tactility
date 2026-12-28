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

/** The steps of the spacing slider, in percent */
constexpr uint8_t SPACING_STEP = 20;
/** The steps of the size slider, in percent */
constexpr uint8_t SIZE_STEP = 10;
constexpr uint8_t MAX_SPACING = 100;
constexpr uint8_t MAX_SIZE = 150;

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
    /** Control sizes, corner radii, borders and launcher icons from 0 (compact) to 100 (regular) and up to MAX_SIZE (enlarged), or empty for the device's default */
    std::optional<uint8_t> size;
    bool animationsEnabled = true;
    /** Theme colours as 0xRRGGBB, or empty for the theme's default colour */
    std::optional<uint32_t> primaryColor;
    std::optional<uint32_t> secondaryColor;
    std::optional<uint32_t> errorColor;
    /** How strongly the primary colour tints the surfaces, from 0 (low) to SURFACE_TINT_LEVEL_COUNT - 1 (high). See getSurfaceTintChroma(). */
    uint8_t surfaceTintLevel = 0;

    bool operator==(const AppearanceSettings&) const = default;
};

constexpr uint8_t SURFACE_TINT_LEVEL_COUNT = 3;

/** @return how strongly the primary colour tints the surfaces at the given level, in thousandths of Oklch chroma */
uint8_t getSurfaceTintChroma(uint8_t tintLevel);

bool load(AppearanceSettings& settings);

AppearanceSettings loadOrGetDefault();

/**
 * Loads the settings, or the defaults when they were never saved.
 * @return false when the saved settings can't be read, which is different from settings that were never saved
 */
bool loadOrGetDefaultIfMissing(AppearanceSettings& settings);

bool save(const AppearanceSettings& settings);

}
