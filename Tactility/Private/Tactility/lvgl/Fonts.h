#pragma once

#include <Tactility/settings/Language.h>

#include <cstddef>
#include <vector>
#include <cstdint>
#include <string>

struct BinFont;

namespace tt::lvgl {

/** Determines all generated fonts: text, icon and monospace */
struct FontConfiguration {
    /** Default text font size in pixels, other font sizes are derived from it */
    uint16_t defaultSize;
    /** TrueType font for regular text, or empty for the system font */
    ::std::string regularFontPath;
    /** TrueType font for monospace text, or empty for the system font */
    ::std::string monoFontPath;
    /** TrueType font of the language pack of the active language, or empty when the language doesn't need one */
    ::std::string languageFontPath = "";
    /** The version of the language pack, for the font cache */
    uint32_t languageFontVersion = 0;
    /** Whether the large text has a font of the language: otherwise it uses the one of the default size */
    bool languageLargeFont = true;
    /** The smallest pixel size of the font of the language, 0 for no limit */
    uint16_t languageMinFontSize = 0;

    bool operator==(const FontConfiguration&) const = default;
};

/**
 * Fonts with more characters than this can take long to generate and use a lot of memory, as all
 * characters of a TTF are rasterized.
 */
constexpr size_t LARGE_FONT_CHARACTER_COUNT = 1000;

/** @return the number of characters in a TrueType font, or 0 when it can't be read */
size_t getTtfCharacterCount(const ::std::string& path);

/**
 * Changing fonts generates them on the device, which needs at least 2 MB of memory in total.
 * Otherwise only the fonts in the firmware are used.
 */
bool isFontChangeSupported();

/** @return the configuration from the appearance settings, with the device defaults for unset values */
FontConfiguration loadFontConfiguration();

/**
 * @return true when the text font of the default size, with its fallbacks, has every character of the UTF-8 text
 * @warning Requires the LVGL lock, as LVGL restarts with other fonts
 */
bool canShowText(const char* text);

/**
 * @return the name of the language for a list, in that language when the fonts can show it, see settings::getDisplayName()
 * @warning Requires the LVGL lock
 */
const char* getLanguageName(settings::Language language);

/**
 * @return the distinct pixel sizes of the fonts of a language pack at a default font size: a size per text size, raised to
 * @a minSize, without the large size when the large text uses the font of the default size
 */
std::vector<uint16_t> getLanguageFontSizes(uint16_t defaultSize, uint16_t minSize, bool largeFont);

/** Sets the font of the language pack that @a language needs, or clears it. Reads files. */
void setLanguageFont(FontConfiguration& configuration, settings::Language language);

/** @return the configuration of the loaded fonts, or loadFontConfiguration() before fonts are loaded */
FontConfiguration getFontConfiguration();

/**
 * Generates the cached fonts for a configuration that aren't cached yet. Doesn't affect the loaded fonts.
 * @return false when a font couldn't be generated, e.g. because a TTF file is invalid
 */
bool updateFontCache(const FontConfiguration& configuration);

/**
 * Loads the text and icon fonts for a configuration and registers them with lvgl-module, replacing
 * the previously loaded fonts. Fonts that aren't cached are generated. A custom TTF that fails is
 * replaced by the system font. Cached fonts of other configurations are deleted.
 * LVGL must not be running.
 */
void loadFonts(const FontConfiguration& configuration);

/**
 * Loads the monospace font of the current configuration (ASCII), generating and caching it when needed.
 * @param[in] size the size in pixels, or 0 for the default text size. Ignored when font changes aren't supported.
 * @return the font, to be released with closeMonoFont(), or nullptr when it couldn't be loaded
 */
BinFont* loadMonoFont(uint16_t size = 0);

/** Closes a font of loadMonoFont(). Its cache file can be deleted after this. */
void closeMonoFont(BinFont* font);

/**
 * Loads the font of the language pack of the current language at the default text size, when it's in the font cache.
 * @return the font, to be released with binfont_close(), or nullptr when the language has no font or it isn't cached
 */
BinFont* loadLanguageFont();

/**
 * Loads the text font of the current configuration at the default size, from the firmware or the font cache, without
 * generating it. Falls back to the system font when a custom font isn't available, and to the system font at the
 * default size of the device, which the firmware has, when the chosen size isn't available.
 * @return the font, to be released with binfont_close(), or nullptr when it isn't available
 */
BinFont* loadBootTextFont();

/** @return whether the current language needs the font of its language pack, as the system fonts lack its characters */
bool isLanguageFontNeeded();

}
