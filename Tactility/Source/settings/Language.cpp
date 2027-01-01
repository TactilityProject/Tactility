#include <Tactility/settings/Language.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/settings/SystemSettings.h>

#include <localisation/localisation.h>

#include <tactility/Memory.hpp>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <cstring>
#include <strings.h>

namespace tt::settings {

constexpr auto* TAG = "Language";

namespace {

struct LanguageInfo {
    Language language;
    const char* tag;
    const char* displayName;
    /** The name for lists that are shown without the font of the language, or nullptr when the system font has its characters */
    const char* latinName;
};

constexpr LanguageInfo LANGUAGES[] = {
    { Language::en_GB, "en-GB", "English (UK)", nullptr },
    { Language::en_US, "en-US", "English (US)", nullptr },
    { Language::fr_FR, "fr-FR", "Français", nullptr },
    { Language::nl_NL, "nl-NL", "Nederlands", nullptr },
    { Language::es_ES, "es-ES", "Español", nullptr },
    { Language::de_DE, "de-DE", "Deutsch", nullptr },
    { Language::pl_PL, "pl-PL", "Polski", nullptr },
    { Language::pt_BR, "pt-BR", "Português (Brasil)", nullptr },
    { Language::tr_TR, "tr-TR", "Türkçe", nullptr },
    { Language::uk_UA, "uk-UA", "Українська", nullptr },
    { Language::zh_CN, "zh-CN", "简体中文", "Chinese (Simplified)" },
    { Language::zh_TW, "zh-TW", "繁體中文", "Chinese (Traditional)" },
    { Language::ja_JP, "ja-JP", "日本語", "Japanese" },
    { Language::ko_KR, "ko-KR", "한국어", "Korean" },
};

static_assert(sizeof(LANGUAGES) / sizeof(LANGUAGES[0]) == static_cast<size_t>(Language::count));

/** Tags that are accepted as another language, e.g. a settings file or a device that uses nl-BE. Saving writes the canonical tag. */
constexpr struct { const char* tag; Language language; } ALIASES[] = {
    { "en-AU", Language::en_GB },
    { "en-IE", Language::en_GB },
    { "en-IN", Language::en_GB },
    { "en-NZ", Language::en_GB },
    { "en-ZA", Language::en_GB },
    { "zh-Hans", Language::zh_CN },
    { "zh-Hans-CN", Language::zh_CN },
    { "zh-SG", Language::zh_CN },
    { "zh-Hant", Language::zh_TW },
    { "zh-Hant-TW", Language::zh_TW },
    { "zh-HK", Language::zh_TW },
    { "zh-MO", Language::zh_TW },
};

/** The language that is used for a tag without a match of its own: any region of it, or the language alone */
constexpr struct { const char* language; Language fallback; } LANGUAGE_DEFAULTS[] = {
    { "en", Language::en_US },
    { "fr", Language::fr_FR },
    { "nl", Language::nl_NL },
    { "es", Language::es_ES },
    { "de", Language::de_DE },
    { "pl", Language::pl_PL },
    { "pt", Language::pt_BR },
    { "tr", Language::tr_TR },
    { "uk", Language::uk_UA },
    { "ja", Language::ja_JP },
    { "ko", Language::ko_KR },
};

const LanguageInfo& getInfo(Language language) {
    for (const auto& info : LANGUAGES) {
        if (info.language == language) {
            return info;
        }
    }
    LOG_E(TAG, "Missing info for language %d", static_cast<int>(language));
    return LANGUAGES[1];
}

} // namespace

/** Serializes the changes of the language */
static Mutex& languageMutex() {
    static Mutex* mutex = [] {
        auto* created = tt::newObject<Mutex>();
        check(created != nullptr);
        mutex_construct(created);
        return created;
    }();
    return *mutex;
}

/** @param[in] expected the language that must be saved, or nullptr for any */
static bool saveLanguage(const Language* expected, Language newLanguage) {
    // The locale follows the saved language in the same order as the saves
    mutex_lock(&languageMutex());
    bool saved = updateSystemSettings([expected, newLanguage](SystemSettings& properties) {
        if (expected != nullptr && properties.language != *expected) {
            return false;
        }
        properties.language = newLanguage;
        return true;
    });
    // The locale only follows the setting when it was saved, so a restart keeps the language that is shown
    saved = saved && localisation_set_locale(getInfo(newLanguage).tag) == ERROR_NONE;
    mutex_unlock(&languageMutex());
    return saved;
}

bool setLanguage(Language newLanguage) {
    return saveLanguage(nullptr, newLanguage);
}

bool compareAndSetLanguage(Language expected, Language language) {
    return saveLanguage(&expected, language);
}

Language getLanguage() {
    SystemSettings properties;
    if (!loadSystemSettings(properties)) {
        return Language::en_US;
    }
    if (!isLanguageAvailable(properties.language, true)) {
        return Language::en_US;
    }
    return properties.language;
}

bool isLanguageAvailable(Language language, bool requirePack) {
#ifdef TT_LANGUAGE_PACKS
    const char* locale = i18n::getLanguagePackLocale(language);
    if (locale == nullptr) {
        return true;
    }
    // The font of a pack is made in the font cache, which needs the memory of a device that can change fonts, and external RAM
    i18n::LanguagePackInfo info;
    if (i18n::getLanguagePackInfo(locale, info) && info.hasFont()) {
        if (!lvgl::isFontChangeSupported()) {
            return false;
        }
#ifdef ESP_PLATFORM
        if (memory_external_total() == 0) {
            return false;
        }
#endif
    }
    return !requirePack || i18n::isLanguagePackUsable(locale);
#else
    (void)requirePack;
    return !needsLanguagePack(language);
#endif
}

std::string toString(Language language) {
    return getInfo(language).tag;
}

bool fromString(const std::string& text, Language& language) {
    // Tags are written with a dash, but an underscore (nl_BE) and any letter case are accepted
    std::string tag = text;
    for (auto& c : tag) {
        c = c == '_' ? '-' : c;
    }

    for (const auto& info : LANGUAGES) {
        if (strcasecmp(tag.c_str(), info.tag) == 0) {
            language = info.language;
            return true;
        }
    }
    for (const auto& alias : ALIASES) {
        if (strcasecmp(tag.c_str(), alias.tag) == 0) {
            language = alias.language;
            return true;
        }
    }
    const auto language_length = tag.find('-');
    const auto language_part = tag.substr(0, language_length);
    for (const auto& entry : LANGUAGE_DEFAULTS) {
        if (strcasecmp(language_part.c_str(), entry.language) == 0) {
            language = entry.fallback;
            return true;
        }
    }
    return false;
}

bool needsLanguagePack(Language language) {
    return language != Language::en_GB && language != Language::en_US;
}

const char* getDisplayName(Language language) {
    return getInfo(language).displayName;
}

bool isListedBefore(Language a, Language b) {
    const auto& infoA = getInfo(a);
    const auto& infoB = getInfo(b);
    const bool latinA = infoA.latinName == nullptr;
    const bool latinB = infoB.latinName == nullptr;
    if (latinA != latinB) {
        return latinA;
    }
    return latinA ? strcasecmp(infoA.displayName, infoB.displayName) < 0 : strcasecmp(infoA.tag, infoB.tag) < 0;
}

const char* getDisplayName(Language language, bool showsNativeName) {
    const auto& info = getInfo(language);
    return info.latinName != nullptr && !showsNativeName ? info.latinName : info.displayName;
}

}
