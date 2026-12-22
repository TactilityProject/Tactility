#pragma once

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <Tactility/settings/Language.h>

#include <localisation/localisation.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/error.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

/** The languages other than English are language packs, which only firmware with language selection supports */
#ifdef CONFIG_TT_LANGUAGE_SELECTION
#define TT_LANGUAGE_PACKS 1
#endif

/**
 * A language pack holds the translations of a language other than English and, for a language whose characters the system
 * fonts don't have, its font. It's a tar archive (see Buildscripts/language-pack.py) with an id: the CRC32 of what it's made
 * from, which the firmware knows from its build. On the CDN it's language-packs/<locale>-<id>.tar in cdn::getFirmwareDataPath(),
 * with <locale>-<id>.json that has its size and CRC32. On an SD card it's languages/<locale>.tar. Its pack.properties names its
 * locale and id, which are checked. It's extracted:
 * - the catalog of each domain to <data path>/system/translations/<domain>/<locale>.tlc, which the localisation module reads
 *   when the domain is opened (see AppTranslations.h) or the locale changes
 * - the font to <data path>/system/languages/<locale>/, with the id of the installed pack in its ".version" file
 * The firmware embeds what the Setup app needs before the pack is installed, see Buildscripts/language-setup.py.
 */
namespace tt::i18n {

/** What the firmware knows about a pack, see Data/system/languages/<locale>.properties of the build */
struct LanguagePackInfo {
    /** The file name of the font in the archive, empty for a pack without a font */
    std::string font;
    /** The approximate number of characters of the font */
    uint32_t glyphs = 0;
    /** Whether the large text has a font of its own: otherwise it uses the font of the default size */
    bool largeFont = true;
    /** The smallest pixel size of the font: the fonts of smaller text are made at this size, 0 for no limit */
    uint16_t minFontSize = 0;
    /** The version of the Setup fonts, which the build makes from the source font of the pack */
    uint32_t setupVersion = 0;
    /** The id of the pack, which names it on the CDN */
    uint32_t packId = 0;
    /** The format of the packs that the firmware can use */
    uint32_t packFormat = 1;

    bool hasFont() const { return !font.empty(); }
};

/** The archive of a pack on the CDN, from its .json */
struct LanguagePackDownload {
    size_t size = 0;
    uint32_t crc32 = 0;
};

/** @return the number of characters from the content of a <locale>.properties, or 0 when it's invalid */
uint32_t parseLanguagePackGlyphs(const std::string& text);

/** @return whether the large text has a font of its own, from the content of a <locale>.properties */
bool parseLanguagePackLargeFont(const std::string& text);

/** @return the smallest pixel size of the font from the content of a <locale>.properties, 0 for no limit */
uint16_t parseLanguagePackMinFontSize(const std::string& text);

/** @return the file name of the font, from the content of a <locale>.properties, empty without one */
std::string parseLanguagePackFont(const std::string& text);

/** @return the characters of the Setup texts from the content of a <locale>.properties */
std::vector<uint32_t> parseLanguagePackSetupCharacters(const std::string& text);

/** @return the version of the Setup fonts from the content of a <locale>.properties, or 0 */
uint32_t parseLanguagePackSetupVersion(const std::string& text);

/** @return the id of the pack from the content of a <locale>.properties or a pack.properties, or 0 */
uint32_t parseLanguagePackId(const std::string& text);

/** @return the format of a pack from the content of a <locale>.properties or a pack.properties, 1 when it isn't set */
uint32_t parseLanguagePackFormat(const std::string& text);

/** Parses the <locale>-<id>.json of a pack. @return false when it isn't valid */
bool parseLanguagePackDownload(const std::string& json, LanguagePackDownload& download);

/** @return whether the content of a pack.properties is for the locale and the pack id */
bool isLanguagePackFor(const std::string& properties, const char* locale, uint32_t packId);

/**
 * The storage that the fonts of a pack take in the font cache: a font per text size
 * @param[in] glyphs the number of characters of the TTF
 * @param[in] sizes the pixel sizes of the text fonts
 * @param[in] bpp the bits per pixel of the fonts
 */
size_t estimateLanguagePackFontCacheSize(uint32_t glyphs, const std::vector<uint16_t>& sizes, uint8_t bpp);

#ifdef TT_LANGUAGE_PACKS

/** A catalog of the Setup app that is part of the firmware */
struct SetupCatalog {
    const char* domain;
    const uint8_t* data;
    size_t size;
};

/** A language that needs a language pack */
struct PackLanguage {
    settings::Language language;
    const char* locale;
    /** The content of the <locale>.properties of the build */
    const uint8_t* properties;
    /** The catalogs that show the Setup app in the language before its pack is installed */
    const SetupCatalog* setupCatalogs;
    size_t setupCatalogCount;
};

/** @return the languages that have a language pack */
const PackLanguage* getPackLanguages(size_t& count);

/** @return the locale of the pack that the language needs, or nullptr for English */
const char* getLanguagePackLocale(settings::Language language);

/** @return the folder of the extracted catalogs of a domain, or an empty string when there is no data path */
std::string getTranslationsDirectory(const char* domain);

/** @return the path of the extracted font of a pack, or an empty string when it has none or there is no data path */
std::string getLanguagePackFontPath(const char* locale);

/** What the firmware knows about the pack. Doesn't read files. @return false when the firmware has no such pack */
bool getLanguagePackInfo(const char* locale, LanguagePackInfo& info);

/**
 * Downloads the <locale>-<id>.json of the pack on the CDN, unless it was downloaded before. Blocks.
 * @param[in] events the event group to wait on
 * @param[in] stopBits bits of @a events that cancel the download. They stay signalled.
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_STATE canceled
 * @retval ERROR_RESOURCE the download failed
 * @retval ERROR_NOT_SUPPORTED the file is invalid
 */
error_t fetchLanguagePackDownload(const char* locale, TaskEventGroup* events, uint32_t stopBits);

/** @return false when the .json of the pack wasn't downloaded */
bool getLanguagePackDownload(const char* locale, LanguagePackDownload& download);

/** @return true when the pack with the id of this firmware is extracted. Reads files. */
bool isLanguagePackInstalled(const char* locale);

/**
 * @return true when a pack is extracted that this firmware can use: the one of its id, or one of another id with the same
 * format, e.g. from before a firmware update. Reads files.
 */
bool isLanguagePackUsable(const char* locale);

/** @return the id of the extracted pack, or 0 without one. Reads a file. */
uint32_t getInstalledLanguagePackId(const char* locale);

/** @return true when a pack of another id that this firmware can use is extracted. Reads files. */
bool isLanguagePackOutdated(const char* locale);

/** Called after a pack was installed, on the task that installed it */
using LanguagePackInstalledListener = void (*)(const char* locale);

/** Sets the function that is called after a pack was installed, or nullptr */
void setLanguagePackInstalledListener(LanguagePackInstalledListener listener);

/**
 * @param[in] archiveSize the size of the archive
 * @param[out] neededBytes the storage that the archive, its extracted files and the fonts take
 * @param[out] freeBytes the free storage of the data path, or 0 when it's unknown
 * @return false when there isn't enough free storage
 */
bool hasLanguagePackSpace(size_t archiveSize, size_t fontCacheSize, uint64_t& neededBytes, uint64_t& freeBytes);

/** @return true when languages/<locale>.tar with the pack of this firmware's id is on a mounted file system, e.g. an SD card. Reads files. */
bool isLanguagePackOnStorage(const char* locale);

/**
 * Installs the pack: copies languages/<locale>.tar from a mounted file system, e.g. an SD card, when it's the pack of this
 * firmware's id, or downloads <locale>-<id>.tar
 * and checks its size and CRC32 (fetching its .json first). Extracts it, checks that its pack.properties is for the locale and
 * the id of this firmware, and deletes the archive. Replaces an installed version. Blocks. Only one pack is installed at a
 * time, and a pack that is installed when it's this call's turn isn't installed again.
 * @param[in] events the event group to wait on, which a download needs: without it only a storage card is used
 * @param[in] stopBits bits of @a events that cancel the download. They stay signalled.
 * @param[in] onProgress called during the download or copy with the bytes that are done and the size of the archive, or nullptr
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_STATE canceled
 * @retval ERROR_RESOURCE a download failed
 * @retval ERROR_NOT_SUPPORTED the archive is damaged or not for this locale or pack id
 * @retval ERROR_UNDEFINED the files couldn't be written
 */
error_t installLanguagePack(const char* locale, TaskEventGroup* events, uint32_t stopBits, const std::function<void(size_t done, size_t total)>& onProgress = nullptr);

/** Deletes the extracted files of a pack. The language must not be active. */
bool deleteLanguagePack(const char* locale);

/**
 * Loads the system catalog of an installed pack (the "tactility" domain). Reads a file. The catalog stays in memory.
 * The catalogs of the apps are read when they start, see AppTranslations.h. Loading it again does nothing, unless another
 * version of the pack was installed since: its catalog then replaces the loaded one.
 */
bool loadLanguagePackCatalogs(const char* locale);

/**
 * Makes the catalogs of the firmware that show the Setup app in the language available to the domains that are opened
 * after this, for when its pack isn't installed. Loading them again does nothing.
 */
void loadLanguageSetupCatalogs(const char* locale);

/** Adds the loaded Setup catalogs of the domain @a name to @a domain. Doesn't read files, so it can run on any task. */
void addLanguageSetupCatalogs(L10nDomain* domain, const char* name);

#endif

}
