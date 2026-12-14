#include <Tactility/lvgl/Fonts.h>

#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/settings/Language.h>

#include <Tactility/lvgl/FontCache.h>
#include <Tactility/lvgl/FontFiles.h>
#include <Tactility/lvgl/FontSizes.h>
#include <Tactility/lvgl/FontVersions.h>
#include <Tactility/settings/AppearanceSettings.h>
#include <Tactility/settings/TerminalSettings.h>

#include <generated_assets.h>

#include <binfont/binfont.h>
#include <binfont/generator.h>
#include <lvgl/binfont.h>
#include <lvgl/fonts.h>
#include <lvgl/icons/names.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>
#include <tactility/utf8.h>
#include <tactility/memory.h>
#include <tactility/Allocator.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

namespace tt::lvgl {

constexpr auto* TAG = "Fonts";
constexpr auto* TEXT_CACHE_PREFIX = "text_";
constexpr auto* MONO_CACHE_PREFIX = "mono_";
constexpr auto* ICON_CACHE_PREFIX = "material_symbols_";
constexpr auto* EMOJI_CACHE_PREFIX = "emoji_";
constexpr auto* LANGUAGE_CACHE_PREFIX = "lang_";
/** Must match get_setup_language_jobs() in Buildscripts/generate-fonts.py */
constexpr auto* SETUP_LANGUAGE_CACHE_PREFIX = "setup_lang_";

using CodepointProvider = std::function<std::vector<uint32_t>()>;

/** A TTF and the codepoints to rasterize from it */
struct FontSource {
    TtfSource ttf;
    uint32_t version;
    /** An empty list rasterizes all codepoints of the TTF */
    CodepointProvider getCodepoints;
    bool custom;
};

/** A font in the font cache */
struct FontRequest {
    std::string fileName;
    TtfSource ttf;
    uint16_t size;
    uint8_t bpp;
    CodepointProvider getCodepoints;
};

struct TextFontDefinition {
    LvglFontSize id;
    const char* name;
};

struct IconFontDefinition {
    LvglIconFont id;
    const char* name;
    const char* const* iconNames;
    size_t iconNameCount;
};

constexpr TextFontDefinition TEXT_FONTS[] = {
    { FONT_SIZE_SMALL, "small" },
    { FONT_SIZE_DEFAULT, "default" },
    { FONT_SIZE_LARGE, "large" },
};

static const IconFontDefinition ICON_FONTS[] = {
    { LVGL_ICON_FONT_STATUSBAR, "statusbar", lvgl_icon_statusbar_names, lvgl_icon_statusbar_name_count },
    { LVGL_ICON_FONT_LAUNCHER, "launcher", lvgl_icon_launcher_names, lvgl_icon_launcher_name_count },
    { LVGL_ICON_FONT_SHARED_DEFAULT, "shared_default", lvgl_icon_shared_names, lvgl_icon_shared_name_count },
    { LVGL_ICON_FONT_SHARED_LARGE, "shared_large", lvgl_icon_shared_names, lvgl_icon_shared_name_count },
};

struct LoadedFont {
    BinFont* binFont;
    lv_font_t* lvFont;
};

/** ESP32 devices without PSRAM skip the large fonts to save memory, unless the fonts are part of the firmware, which doesn't use RAM */
static bool hasLimitedMemory() {
#ifdef ESP_PLATFORM
    return memory_external_total() == 0 && !hasGeneratedFonts();
#else
    return false;
#endif
}

/** The default text font replaces the large one when it isn't generated */
static bool isTextFontGenerated(LvglFontSize fontSize) {
    return fontSize != FONT_SIZE_LARGE || !hasLimitedMemory();
}

/** The shared icon font replaces the 2x one when it isn't generated */
static bool isIconFontGenerated(LvglIconFont iconFont) {
    return iconFont != LVGL_ICON_FONT_SHARED_LARGE || !hasLimitedMemory();
}

/**
 * The font that has the glyphs that a text font lacks, such as LV_SYMBOL_*.
 * On devices, LV_FONT_DEFAULT is the built-in font of the default font size. The simulator has a few built-in fonts,
 * so the symbols get the one that is closest to the size of the profile.
 */
static const lv_font_t* getSymbolFont(uint16_t size) {
#ifdef ESP_PLATFORM
    (void)size;
    return LV_FONT_DEFAULT;
#else
    struct Candidate {
        uint16_t size;
        const lv_font_t* font;
    };
    static const Candidate candidates[] = {
#if LV_FONT_MONTSERRAT_14
        { 14, &lv_font_montserrat_14 },
#endif
#if LV_FONT_MONTSERRAT_18
        { 18, &lv_font_montserrat_18 },
#endif
#if LV_FONT_MONTSERRAT_24
        { 24, &lv_font_montserrat_24 },
#endif
#if LV_FONT_MONTSERRAT_32
        { 32, &lv_font_montserrat_32 },
#endif
    };
    const lv_font_t* best = LV_FONT_DEFAULT;
    int bestDistance = 1 << 30;
    for (const auto& candidate : candidates) {
        const int distance = std::abs(static_cast<int>(candidate.size) - static_cast<int>(size));
        if (distance < bestDistance) {
            bestDistance = distance;
            best = candidate.font;
        }
    }
    return best;
#endif
}

static std::vector<LoadedFont> loadedFonts;
static std::optional<FontConfiguration> activeConfiguration;

/** Monospace fonts read their glyphs from the cache file while they're open, so their files aren't deleted */
struct OpenMonoFont {
    BinFont* font;
    std::string fileName;
};

// Guarded by the configuration mutex. The type of tt::std::vector, whose header would make std:: refer to tt::std in this file.
static std::vector<OpenMonoFont, OptExternalAllocator<OpenMonoFont>> openMonoFonts;

static Mutex& getConfigurationMutex() {
    static Mutex mutex = [] {
        Mutex result;
        mutex_construct(&result);
        return result;
    }();
    return mutex;
}

size_t getTtfCharacterCount(const std::string& path) {
    uint32_t* codepoints = nullptr;
    size_t count = 0;
    if (binfont_get_ttf_codepoints(path.c_str(), &codepoints, &count) != ERROR_NONE) {
        return 0;
    }
    memory_free(codepoints);
    return count;
}

/** A TTF of the system, see FontFiles.h: the downloaded file, or the embedded one. The path doesn't exist when it's neither. */
static TtfSource getSystemTtf(const char* assetPath) {
    const RemoteAsset* asset = findSystemFontFile(assetPath);
    if (asset == nullptr) {
        return {};
    }
    if (asset->data != nullptr && !isSystemFontFileDownloaded(*asset)) {
        return { "", asset->data, asset->size };
    }
    return { getSystemFontFilePath(*asset) };
}

static FontSource getSystemSource(const char* assetPath, uint32_t systemVersion) {
    return { getSystemTtf(assetPath), systemVersion, [] { return std::vector<uint32_t>(); }, false };
}

static FontSource getSource(const std::string& customPath, const char* systemAssetPath, uint32_t systemVersion) {
    if (!customPath.empty()) {
        const uint32_t version = getFontFileVersion(customPath);
        if (version != 0) {
            auto get_codepoints = [customPath] {
                const size_t count = getTtfCharacterCount(customPath);
                if (count > LARGE_FONT_CHARACTER_COUNT) {
                    LOG_W(TAG, "%s has %zu characters, generating it can take long and use a lot of memory", customPath.c_str(), count);
                }
                return std::vector<uint32_t>();
            };
            return { { customPath }, version, get_codepoints, true };
        }
        LOG_W(TAG, "%s not found, using the system font", customPath.c_str());
    }
    return getSystemSource(systemAssetPath, systemVersion);
}

static FontSource getTextSource(const FontConfiguration& configuration) {
    return getSource(configuration.regularFontPath, SYSTEM_FONT_TEXT, TT_TEXT_FONT_VERSION);
}

static FontSource getMonoSource(const FontConfiguration& configuration) {
    return getSource(configuration.monoFontPath, SYSTEM_FONT_MONO, TT_MONO_FONT_VERSION);
}

static FontRequest getTextRequest(const FontConfiguration& configuration, const FontSource& source, const TextFontDefinition& definition, uint8_t bpp) {
    const uint16_t size = getTextFontSize(configuration.defaultSize, definition.id);
    return { getCachedFontFileName(TEXT_CACHE_PREFIX, definition.name, size, bpp, source.version), source.ttf, size, bpp, source.getCodepoints };
}

/** The emoji font that is the fallback of a text font, at the same size */
static FontRequest getEmojiRequest(const FontConfiguration& configuration, const TextFontDefinition& definition, uint8_t bpp) {
    const uint16_t size = getTextFontSize(configuration.defaultSize, definition.id);
    return {
        getCachedFontFileName(EMOJI_CACHE_PREFIX, definition.name, size, bpp, TT_EMOJI_FONT_VERSION),
        getSystemTtf(SYSTEM_FONT_EMOJI),
        size,
        bpp,
        [] { return std::vector<uint32_t>(); }
    };
}

/** The font of the language pack that is the fallback of a text font, at the same size */
/** The pixel size of a font of a language for a text size: never below the smallest size of the language */
static uint16_t getLanguageFontSize(uint16_t defaultSize, uint16_t minSize, LvglFontSize fontSize) {
    const uint16_t size = getTextFontSize(defaultSize, fontSize);
    return size < minSize ? minSize : size;
}

/** The font of the language pack for a text size. Text sizes with the same pixel size share it. */
static FontRequest getLanguageRequest(const FontConfiguration& configuration, LvglFontSize fontSize, uint8_t bpp) {
    const uint16_t size = getLanguageFontSize(configuration.defaultSize, configuration.languageMinFontSize, fontSize);
    return {
        getCachedFontFileName(LANGUAGE_CACHE_PREFIX, "text", size, bpp, configuration.languageFontVersion),
        { configuration.languageFontPath },
        size,
        bpp,
        [] { return std::vector<uint32_t>(); }
    };
}

#ifdef TT_LANGUAGE_PACKS

static BinFont* load(const FontRequest& request);
static lv_font_t* createLvglFont(BinFont* font);

/**
 * The font of the Setup texts of a language with a pack, at the small or the default size, see Buildscripts/language-pack.py.
 * The firmware has it at the device's default font size. It's made from the font of the pack when that's available.
 * @return false when the firmware doesn't have the font and it can't be made
 */
static bool getSetupLanguageRequest(const FontConfiguration& configuration, const i18n::PackLanguage& language, LvglFontSize fontSize, uint8_t bpp, FontRequest& request) {
    i18n::LanguagePackInfo info;
    if (!i18n::getLanguagePackInfo(language.locale, info) || !info.hasFont()) {
        return false;
    }
    const uint16_t size = getLanguageFontSize(configuration.defaultSize, info.minFontSize, fontSize);
    auto fileName = getCachedFontFileName(SETUP_LANGUAGE_CACHE_PREFIX, language.locale, size, bpp, info.setupVersion);
    const uint8_t* data = nullptr;
    size_t dataSize = 0;
    TtfSource ttf;
    if (i18n::isLanguagePackUsable(language.locale)) {
        ttf = { i18n::getLanguagePackFontPath(language.locale) };
    } else if (!findGeneratedFont(fileName, data, dataSize)) {
        // Without the source font, the font of the firmware is used at the bits per pixel that the build chose, which can
        // differ from the display, e.g. on a device that finds out at runtime which display it has
        bool found = false;
        for (const uint8_t otherBpp : { 4, 2, 1 }) {
            fileName = getCachedFontFileName(SETUP_LANGUAGE_CACHE_PREFIX, language.locale, size, otherBpp, info.setupVersion);
            if (otherBpp != bpp && findGeneratedFont(fileName, data, dataSize)) {
                bpp = otherBpp;
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    const auto* properties = reinterpret_cast<const char*>(language.properties);
    request = { fileName, ttf, size, bpp, [properties] { return i18n::parseLanguagePackSetupCharacters(properties); } };
    return true;
}

/**
 * Loads the fonts of the Setup texts of the languages with a pack at a size, chained to the symbol font.
 * @return the first of them, or nullptr when there are none
 */
/** @return whether the Setup fonts of every language have the same pixel size for the small and the default text */
static bool hasSameSetupLanguageFontSizes(const FontConfiguration& configuration) {
    size_t count = 0;
    const auto* languages = i18n::getPackLanguages(count);
    for (size_t i = 0; i < count; i++) {
        i18n::LanguagePackInfo info;
        if (!i18n::getLanguagePackInfo(languages[i].locale, info) || !info.hasFont()) {
            continue;
        }
        if (getLanguageFontSize(configuration.defaultSize, info.minFontSize, FONT_SIZE_SMALL) !=
            getLanguageFontSize(configuration.defaultSize, info.minFontSize, FONT_SIZE_DEFAULT)) {
            return false;
        }
    }
    return true;
}

static const lv_font_t* loadSetupLanguageFonts(const FontConfiguration& configuration, LvglFontSize fontSize, uint8_t bpp, std::vector<std::string>& fileNames) {
    const lv_font_t* first = nullptr;
    size_t count = 0;
    const auto* languages = i18n::getPackLanguages(count);
    for (size_t i = 0; i < count; i++) {
        FontRequest request;
        if (!getSetupLanguageRequest(configuration, languages[i], fontSize, bpp, request)) {
            continue;
        }
        BinFont* font = load(request);
        lv_font_t* lv_font = font != nullptr ? createLvglFont(font) : nullptr;
        if (lv_font == nullptr) {
            continue;
        }
        fileNames.push_back(request.fileName);
        lv_font->fallback = first != nullptr ? first : getSymbolFont(request.size);
        first = lv_font;
    }
    return first;
}

#endif

static FontRequest getMonoRequest(const FontConfiguration& configuration, const FontSource& source, uint8_t bpp, uint16_t size = 0) {
    if (size == 0) {
        size = configuration.defaultSize;
    }
    return { getCachedFontFileName(MONO_CACHE_PREFIX, "mono", size, bpp, source.version), source.ttf, size, bpp, source.getCodepoints };
}

/** The size of the Terminal's font, or 0 for the default size */
static uint16_t getTerminalFontSize() {
    return isFontChangeSupported() ? settings::terminal::get().fontSize : 0;
}

/** Parses a .codepoints file: one "<name> <hex codepoint>" pair per line */
static std::unordered_map<std::string, uint32_t> loadIconCodepoints() {
    std::unordered_map<std::string, uint32_t> codepoints;
    const char* line = reinterpret_cast<const char*>(asset_fonts_MaterialSymbolsRounded_codepoints);
    const char* end = line + asset_fonts_MaterialSymbolsRounded_codepoints_size;
    while (line < end) {
        const char* line_end = static_cast<const char*>(memchr(line, '\n', end - line));
        if (line_end == nullptr) {
            line_end = end;
        }
        const char* separator = static_cast<const char*>(memchr(line, ' ', line_end - line));
        if (separator != nullptr) {
            codepoints[std::string(line, separator - line)] = static_cast<uint32_t>(strtoul(std::string(separator + 1, line_end).c_str(), nullptr, 16));
        }
        line = line_end + 1;
    }
    return codepoints;
}

static FontRequest getIconRequest(const FontConfiguration& configuration, const IconFontDefinition& definition, uint8_t bpp) {
    const uint16_t size = getIconFontSize(configuration.defaultSize, definition.id);
    auto get_codepoints = [&definition] {
        static const auto codepoint_map = loadIconCodepoints();
        std::vector<uint32_t> codepoints;
        codepoints.reserve(definition.iconNameCount);
        for (size_t i = 0; i < definition.iconNameCount; i++) {
            const auto entry = codepoint_map.find(definition.iconNames[i]);
            if (entry != codepoint_map.end()) {
                codepoints.push_back(entry->second);
            } else {
                LOG_W(TAG, "No codepoint for icon %s", definition.iconNames[i]);
            }
        }
        return codepoints;
    };
    return {
        getCachedFontFileName(ICON_CACHE_PREFIX, definition.name, size, bpp, LVGL_ICON_FONT_VERSION),
        getSystemTtf(SYSTEM_FONT_ICONS),
        size,
        bpp,
        get_codepoints
    };
}

/** Fonts that aren't part of the firmware are loaded into RAM without external memory */
static void warnWhenInRam(const FontRequest& request) {
    if (memory_external_total() == 0) {
        LOG_W(TAG, "%s is not part of the firmware, so it is or will be in RAM", request.fileName.c_str());
    }
}

static BinFont* load(const FontRequest& request) {
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (findGeneratedFont(request.fileName, data, size)) {
        BinFont* font = nullptr;
        if (binfont_open_memory(data, size, false, &font) == ERROR_NONE) {
            return font;
        }
        LOG_E(TAG, "Failed to open %s from the firmware", request.fileName.c_str());
    }
    warnWhenInRam(request);
    return loadOrGenerateFont(request.fileName, request.ttf, request.size, request.bpp, request.getCodepoints);
}

static bool ensureCached(const FontRequest& request) {
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (findGeneratedFont(request.fileName, data, size)) {
        return true;
    }
    warnWhenInRam(request);
    return ensureCachedFont(request.fileName, request.ttf, request.size, request.bpp, request.getCodepoints);
}

static lv_font_t* createLvglFont(BinFont* font) {
    lv_font_t* lv_font = lvgl_binfont_create(font);
    if (lv_font == nullptr) {
        LOG_E(TAG, "Failed to create LVGL font");
        binfont_close(font);
        return nullptr;
    }
    loadedFonts.push_back({ font, lv_font });
    return lv_font;
}

static void unloadFonts() {
    for (const auto& definition : TEXT_FONTS) {
        lvgl_set_text_font(definition.id, nullptr, 0);
    }
    for (const auto& definition : ICON_FONTS) {
        lvgl_set_icon_font(definition.id, nullptr, 0);
    }
    for (const auto& loaded : loadedFonts) {
        lvgl_binfont_destroy(loaded.lvFont);
        binfont_close(loaded.binFont);
    }
    loadedFonts.clear();
}

bool isFontChangeSupported() {
    constexpr size_t MINIMUM_TOTAL_MEMORY = 2 * 1024 * 1024;
    return memory_heap_total() + memory_external_total() >= MINIMUM_TOTAL_MEMORY;
}

FontConfiguration loadFontConfiguration() {
    if (!isFontChangeSupported()) {
        return { .defaultSize = getDefaultFontSize(), .regularFontPath = "", .monoFontPath = "" };
    }
    const auto settings = settings::appearance::loadOrGetDefault();
    FontConfiguration configuration = {
        .defaultSize = settings.fontSize != 0 ? settings.fontSize : getDefaultFontSize(),
        .regularFontPath = settings.regularFontPath,
        .monoFontPath = settings.monoFontPath,
    };
    // Fonts of another size are made from the system TTFs, which can be deleted
    if (configuration.defaultSize != getDefaultFontSize() && !areSystemFontFilesAvailable()) {
        LOG_W(TAG, "The system fonts for size %u aren't downloaded, using size %u", configuration.defaultSize, getDefaultFontSize());
        configuration.defaultSize = getDefaultFontSize();
    }
    setLanguageFont(configuration, settings::getLanguage());
    return configuration;
}

bool canShowText(const char* text) {
    const lv_font_t* font = lvgl_get_text_font(FONT_SIZE_DEFAULT);
    const char* end = text + strlen(text);
    while (text < end) {
        uint32_t letter;
        if (!utf8_next(&text, end, &letter)) {
            return false;
        }
        lv_font_glyph_dsc_t glyph;
        if (letter > 0x7F && !lv_font_get_glyph_dsc(font, &glyph, letter, 0)) {
            return false;
        }
    }
    return true;
}

const char* getLanguageName(settings::Language language) {
    return settings::getDisplayName(language, canShowText(settings::getDisplayName(language)));
}

std::vector<uint16_t> getLanguageFontSizes(uint16_t defaultSize, uint16_t minSize, bool largeFont) {
    std::vector<uint16_t> sizes;
    for (const auto fontSize : { FONT_SIZE_SMALL, FONT_SIZE_DEFAULT, FONT_SIZE_LARGE }) {
        if (fontSize == FONT_SIZE_LARGE && !largeFont) {
            continue;
        }
        const uint16_t size = getLanguageFontSize(defaultSize, minSize, fontSize);
        if (std::find(sizes.begin(), sizes.end(), size) == sizes.end()) {
            sizes.push_back(size);
        }
    }
    return sizes;
}

void setLanguageFont(FontConfiguration& configuration, settings::Language language) {
    configuration.languageFontPath.clear();
    configuration.languageFontVersion = 0;
    configuration.languageLargeFont = true;
    configuration.languageMinFontSize = 0;
#ifdef TT_LANGUAGE_PACKS
    i18n::LanguagePackInfo info;
    const char* locale = i18n::getLanguagePackLocale(language);
    if (locale != nullptr && i18n::getLanguagePackInfo(locale, info) && info.hasFont() && i18n::isLanguagePackUsable(locale)) {
        configuration.languageFontPath = i18n::getLanguagePackFontPath(locale);
        // Changes when the pack is installed again, also when the file system keeps no modification times
        configuration.languageFontVersion = getFontFileVersion(configuration.languageFontPath) ^ i18n::getInstalledLanguagePackId(locale);
        configuration.languageLargeFont = info.largeFont;
        configuration.languageMinFontSize = info.minFontSize;
    }
#else
    (void)language;
#endif
}

FontConfiguration getFontConfiguration() {
    auto& mutex = getConfigurationMutex();
    mutex_lock(&mutex);
    const std::optional<FontConfiguration> active = activeConfiguration;
    mutex_unlock(&mutex);
    return active.has_value() ? *active : loadFontConfiguration();
}

bool updateFontCache(const FontConfiguration& configuration) {
    const uint8_t bpp = getGeneratedFontBpp();

    const auto text_source = getTextSource(configuration);
    for (const auto& definition : TEXT_FONTS) {
        if (!isTextFontGenerated(definition.id)) {
            continue;
        }
        if (!ensureCached(getTextRequest(configuration, text_source, definition, bpp)) || !ensureCached(getEmojiRequest(configuration, definition, bpp))) {
            return false;
        }
        const bool hasLanguageFont = definition.id != FONT_SIZE_LARGE || configuration.languageLargeFont;
        if (!configuration.languageFontPath.empty() && hasLanguageFont && !ensureCached(getLanguageRequest(configuration, definition.id, bpp))) {
            return false;
        }
    }
    for (const auto& definition : ICON_FONTS) {
        if (isIconFontGenerated(definition.id) && !ensureCached(getIconRequest(configuration, definition, bpp))) {
            return false;
        }
    }
    return ensureCached(getMonoRequest(configuration, getMonoSource(configuration), bpp));
}

void loadFonts(const FontConfiguration& configuration) {
    unloadFonts();
    const uint8_t bpp = getGeneratedFontBpp();

    std::vector<std::string> text_file_names;
    std::vector<std::string> emoji_file_names;
    std::vector<std::string> language_file_names;
    std::vector<std::string> setup_language_file_names;
    /** The fonts of the language per text size: text sizes with the same pixel size share one */
    const lv_font_t* language_fonts[3] = {};
    // The Setup texts of the languages with a pack, at the small and the default size. The large text uses the default size.
    const lv_font_t* setup_language_fonts[2] = {};
#ifdef TT_LANGUAGE_PACKS
    setup_language_fonts[1] = loadSetupLanguageFonts(configuration, FONT_SIZE_DEFAULT, bpp, setup_language_file_names);
    // The small text shares the fonts of the default size when they're raised to the same size
    setup_language_fonts[0] = hasSameSetupLanguageFontSizes(configuration)
        ? setup_language_fonts[1]
        : loadSetupLanguageFonts(configuration, FONT_SIZE_SMALL, bpp, setup_language_file_names);
#endif
    if (!configuration.languageFontPath.empty()) {
        for (const auto& definition : TEXT_FONTS) {
            const size_t index = static_cast<size_t>(definition.id);
            if (!isTextFontGenerated(definition.id) || index >= 3) {
                continue;
            }
            if (definition.id == FONT_SIZE_LARGE && !configuration.languageLargeFont) {
                // The language has no large font: the one of the default size
                language_fonts[index] = language_fonts[static_cast<size_t>(FONT_SIZE_DEFAULT)];
                continue;
            }
            const auto language_request = getLanguageRequest(configuration, definition.id, bpp);
            const auto loaded = std::find(language_file_names.begin(), language_file_names.end(), language_request.fileName);
            if (loaded != language_file_names.end()) {
                // Another text size has the same pixel size
                for (const auto& other : TEXT_FONTS) {
                    const size_t other_index = static_cast<size_t>(other.id);
                    if (other_index < 3 && language_fonts[other_index] != nullptr &&
                        getLanguageRequest(configuration, other.id, bpp).fileName == language_request.fileName) {
                        language_fonts[index] = language_fonts[other_index];
                    }
                }
                continue;
            }
            BinFont* language_font = load(language_request);
            lv_font_t* lv_language_font = language_font != nullptr ? createLvglFont(language_font) : nullptr;
            if (lv_language_font != nullptr) {
                language_file_names.push_back(language_request.fileName);
                lv_language_font->fallback = getSymbolFont(language_request.size);
                language_fonts[index] = lv_language_font;
            }
        }
    }

    const auto text_source = getTextSource(configuration);
    for (const auto& definition : TEXT_FONTS) {
        if (!isTextFontGenerated(definition.id)) {
            continue;
        }
        auto request = getTextRequest(configuration, text_source, definition, bpp);
        BinFont* font = load(request);
        if (font == nullptr && text_source.custom) {
            LOG_W(TAG, "Falling back to the system font for %s text", definition.name);
            request = getTextRequest(configuration, getSystemSource(SYSTEM_FONT_TEXT, TT_TEXT_FONT_VERSION), definition, bpp);
            font = load(request);
        }
        if (font == nullptr) {
            continue;
        }
        text_file_names.push_back(request.fileName);
        lv_font_t* lv_font = createLvglFont(font);
        if (lv_font != nullptr) {
            // Glyphs that the font lacks come from the emoji font, the font of the language, the Setup fonts of the languages
            // with a pack and LVGL's built-in font (LV_SYMBOL_*)
            // The font of the language has every character of the Setup fonts
            const size_t index = static_cast<size_t>(definition.id);
            const lv_font_t* language_font = index < 3 ? language_fonts[index] : nullptr;
            const lv_font_t* setup_language_font = setup_language_fonts[definition.id == FONT_SIZE_SMALL ? 0 : 1];
            const lv_font_t* fallback = language_font != nullptr ? language_font : (setup_language_font != nullptr ? setup_language_font : getSymbolFont(request.size));
            const auto emoji_request = getEmojiRequest(configuration, definition, bpp);
            BinFont* emoji_font = load(emoji_request);
            lv_font_t* lv_emoji_font = emoji_font != nullptr ? createLvglFont(emoji_font) : nullptr;
            if (lv_emoji_font != nullptr) {
                emoji_file_names.push_back(emoji_request.fileName);
                lv_emoji_font->fallback = fallback;
                fallback = lv_emoji_font;
            }
            lv_font->fallback = fallback;
            lvgl_set_text_font(definition.id, lv_font, request.size);
        }
    }

    if (!isTextFontGenerated(FONT_SIZE_LARGE)) {
        lvgl_set_text_font(FONT_SIZE_LARGE, lvgl_get_text_font(FONT_SIZE_DEFAULT), lvgl_get_text_font_height(FONT_SIZE_DEFAULT));
    }

    std::vector<std::string> icon_file_names;
    for (const auto& definition : ICON_FONTS) {
        if (!isIconFontGenerated(definition.id)) {
            continue;
        }
        const auto request = getIconRequest(configuration, definition, bpp);
        BinFont* font = load(request);
        if (font == nullptr) {
            continue;
        }
        icon_file_names.push_back(request.fileName);
        lv_font_t* lv_font = createLvglFont(font);
        if (lv_font != nullptr) {
            lvgl_set_icon_font(definition.id, lv_font, request.size);
        }
    }

    if (!isIconFontGenerated(LVGL_ICON_FONT_SHARED_LARGE)) {
        lvgl_set_icon_font(LVGL_ICON_FONT_SHARED_LARGE, lvgl_get_shared_icon_default_font(), lvgl_get_shared_icon_default_font_height());
    }

    deleteStaleCachedFonts(TEXT_CACHE_PREFIX, text_file_names);
    deleteStaleCachedFonts(ICON_CACHE_PREFIX, icon_file_names);
    deleteStaleCachedFonts(EMOJI_CACHE_PREFIX, emoji_file_names);
    deleteStaleCachedFonts(LANGUAGE_CACHE_PREFIX, language_file_names);
    deleteStaleCachedFonts(SETUP_LANGUAGE_CACHE_PREFIX, setup_language_file_names);
    deleteStaleSystemFontFiles();
    const auto mono_source = getMonoSource(configuration);
    std::vector<std::string> mono_file_names {
        getMonoRequest(configuration, mono_source, bpp).fileName,
        getMonoRequest(configuration, mono_source, bpp, getTerminalFontSize()).fileName
    };

    auto& mutex = getConfigurationMutex();
    mutex_lock(&mutex);
    for (const auto& open_font : openMonoFonts) {
        mono_file_names.push_back(open_font.fileName);
    }
    mutex_unlock(&mutex);
    deleteStaleCachedFonts(MONO_CACHE_PREFIX, mono_file_names);

    mutex_lock(&mutex);
    activeConfiguration = configuration;
    mutex_unlock(&mutex);
}

BinFont* loadLanguageFont() {
    const auto configuration = getFontConfiguration();
    if (configuration.languageFontPath.empty()) {
        return nullptr;
    }
    // Generating the font takes long, which the boot screen can't wait for
    const auto request = getLanguageRequest(configuration, FONT_SIZE_DEFAULT, getGeneratedFontBpp());
    BinFont* font = openCachedFont(request.fileName);
    if (font == nullptr) {
        LOG_W(TAG, "The language font isn't cached");
    }
    return font;
}

BinFont* loadBootTextFont() {
    const auto configuration = getFontConfiguration();
    const uint8_t bpp = getGeneratedFontBpp();
    const auto& definition = TEXT_FONTS[static_cast<size_t>(FONT_SIZE_DEFAULT)];
    const auto source = getTextSource(configuration);
    const auto system_source = getSystemSource(SYSTEM_FONT_TEXT, TT_TEXT_FONT_VERSION);
    BinFont* font = openCachedFont(getTextRequest(configuration, source, definition, bpp).fileName);
    if (font == nullptr && source.custom) {
        font = openCachedFont(getTextRequest(configuration, system_source, definition, bpp).fileName);
    }
    // The firmware has the system font at the default size of the device, at the bits per pixel that the build chose,
    // which can differ from the display, e.g. on a device that finds out at runtime which display it has
    auto default_configuration = configuration;
    default_configuration.defaultSize = getDefaultFontSize();
    for (const uint8_t firmwareBpp : { bpp, uint8_t { 4 }, uint8_t { 2 }, uint8_t { 1 } }) {
        if (font != nullptr) {
            break;
        }
        font = openCachedFont(getTextRequest(default_configuration, system_source, definition, firmwareBpp).fileName);
    }
    if (font == nullptr) {
        LOG_W(TAG, "The text font isn't available");
    }
    return font;
}

bool isLanguageFontNeeded() {
#ifdef TT_LANGUAGE_PACKS
    i18n::LanguagePackInfo info;
    const char* locale = i18n::getLanguagePackLocale(settings::getLanguage());
    return locale != nullptr && i18n::getLanguagePackInfo(locale, info) && info.hasFont();
#else
    return false;
#endif
}

BinFont* loadMonoFont(uint16_t size) {
    if (!isFontChangeSupported()) {
        size = 0;
    }
    const auto configuration = getFontConfiguration();
    const uint8_t bpp = getGeneratedFontBpp();
    const auto source = getMonoSource(configuration);
    auto request = getMonoRequest(configuration, source, bpp, size);
    BinFont* font = load(request);
    if (font == nullptr && source.custom) {
        LOG_W(TAG, "Falling back to the system monospace font");
        request = getMonoRequest(configuration, getSystemSource(SYSTEM_FONT_MONO, TT_MONO_FONT_VERSION), bpp, size);
        font = load(request);
    }
    if (font != nullptr) {
        auto& mutex = getConfigurationMutex();
        mutex_lock(&mutex);
        openMonoFonts.push_back({ font, request.fileName });
        mutex_unlock(&mutex);
    }
    return font;
}

void closeMonoFont(BinFont* font) {
    if (font == nullptr) {
        return;
    }
    auto& mutex = getConfigurationMutex();
    mutex_lock(&mutex);
    std::erase_if(openMonoFonts, [font](const OpenMonoFont& open_font) { return open_font.font == font; });
    mutex_unlock(&mutex);
    binfont_close(font);
}

}
