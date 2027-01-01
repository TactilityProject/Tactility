#pragma once

#include <string>

namespace tt::settings {

enum class Language {
    en_GB,
    en_US,
    fr_FR,
    nl_NL,
    es_ES,
    de_DE,
    zh_CN,
    zh_TW,
    ja_JP,
    ko_KR,
    pl_PL,
    pt_BR,
    tr_TR,
    uk_UA,
    count
};

/** Saves the language and makes it the active locale. Neither changes when the settings can't be saved. @return true on success */
bool setLanguage(Language language);

/**
 * Like setLanguage(), but only when the saved language is still @a expected, e.g. because the user may have picked another
 * one meanwhile. The check and the save can't be interleaved with another change of the language.
 * @return true when the language was saved and set
 */
bool compareAndSetLanguage(Language expected, Language language);

/** The saved language. A language that this device can't show (see isLanguageAvailable()) is the default language. */
Language getLanguage();

/**
 * Whether the device can show the language. A language other than English needs its language pack, and a pack with a font
 * also needs a device that can change fonts (see lvgl::isFontChangeSupported()) with external RAM.
 * @param[in] requirePack false to also accept a language whose pack isn't installed yet. An outdated pack that the firmware
 * can use counts as installed. Reads files.
 */
bool isLanguageAvailable(Language language, bool requirePack);

/** Whether the language needs a language pack for its translations and maybe its font: every language but English */
bool needsLanguagePack(Language language);

::std::string toString(Language language);

bool fromString(const ::std::string& text, Language& language);

/** The name of the language in that language, for showing in a list */
const char* getDisplayName(Language language);

/**
 * The name of the language for a list: the name in that language, or a Latin name when the fonts can't show it.
 * A language that needs a language pack has characters that the fonts only have with its pack or its Setup fonts.
 */
const char* getDisplayName(Language language, bool showsNativeName);

/**
 * The order of languages in a list: the languages that the system fonts can show sorted by their name in that language,
 * then the others sorted by their tag. @return true when @a a comes before @a b
 */
bool isListedBefore(Language a, Language b);

}
