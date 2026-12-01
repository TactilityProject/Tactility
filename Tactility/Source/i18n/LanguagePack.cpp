#include <Tactility/i18n/LanguagePack.h>

#include <Tactility/CdnFile.h>
#include <Tactility/file/File.h>

#include <cJSON.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#ifdef TT_LANGUAGE_PACKS
#include <generated_assets.h>
#include <minitar.h>

#include <tactility/Allocator.hpp>
#include <tactility/Memory.hpp>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/filesystem/file.h>
#include <tactility/filesystem/path.h>
#include <tactility/filesystem/directory.h>
#include <tactility/filesystem/file_system.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/paths.h>

#include <cstdio>
#endif

namespace tt::i18n {

namespace {

/** @return the value of a "key=value" line, or an empty string */
std::string findProperty(const std::string& text, const char* key) {
    const std::string prefix = std::string(key) + "=";
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind(prefix, 0) == 0) {
            return line.substr(prefix.size());
        }
    }
    return "";
}

bool parseHex(const std::string& text, uint32_t& value) {
    if (text.empty() || text.size() > 8) {
        return false;
    }
    char* end = nullptr;
    value = static_cast<uint32_t>(strtoul(text.c_str(), &end, 16));
    return end != nullptr && *end == '\0';
}

}

uint32_t parseLanguagePackGlyphs(const std::string& text) {
    const std::string value = findProperty(text, "glyphs");
    char* parseEnd = nullptr;
    const unsigned long glyphs = strtoul(value.c_str(), &parseEnd, 10);
    return !value.empty() && parseEnd != nullptr && *parseEnd == '\0' ? static_cast<uint32_t>(glyphs) : 0;
}

bool parseLanguagePackLargeFont(const std::string& text) {
    return findProperty(text, "large_font") != "false";
}

uint16_t parseLanguagePackMinFontSize(const std::string& text) {
    const std::string value = findProperty(text, "min_font_size");
    char* parseEnd = nullptr;
    const unsigned long size = strtoul(value.c_str(), &parseEnd, 10);
    return !value.empty() && parseEnd != nullptr && *parseEnd == '\0' && size <= UINT16_MAX ? static_cast<uint16_t>(size) : 0;
}

std::string parseLanguagePackFont(const std::string& text) {
    return findProperty(text, "font");
}

std::vector<uint32_t> parseLanguagePackSetupCharacters(const std::string& text) {
    const std::string value = findProperty(text, "setup_characters");
    std::vector<uint32_t> codepoints;
    for (size_t i = 0; i < value.size();) {
        const auto byte = static_cast<uint8_t>(value[i]);
        const size_t length = byte < 0x80 ? 1 : (byte >> 5) == 0x6 ? 2 : (byte >> 4) == 0xE ? 3 : (byte >> 3) == 0x1E ? 4 : 0;
        if (length == 0 || i + length > value.size()) {
            break;
        }
        uint32_t codepoint = length == 1 ? byte : byte & (0xFF >> (length + 1));
        for (size_t j = 1; j < length; j++) {
            codepoint = (codepoint << 6) | (static_cast<uint8_t>(value[i + j]) & 0x3F);
        }
        codepoints.push_back(codepoint);
        i += length;
    }
    return codepoints;
}

uint32_t parseLanguagePackSetupVersion(const std::string& text) {
    uint32_t version = 0;
    return parseHex(findProperty(text, "setup_version"), version) ? version : 0;
}

uint32_t parseLanguagePackId(const std::string& text) {
    uint32_t id = 0;
    return parseHex(findProperty(text, "pack_id"), id) ? id : 0;
}

uint32_t parseLanguagePackFormat(const std::string& text) {
    const std::string value = findProperty(text, "pack_format");
    char* parseEnd = nullptr;
    const unsigned long format = strtoul(value.c_str(), &parseEnd, 10);
    return !value.empty() && parseEnd != nullptr && *parseEnd == '\0' ? static_cast<uint32_t>(format) : 1;
}

bool parseLanguagePackDownload(const std::string& json, LanguagePackDownload& download) {
    cJSON* root = cJSON_ParseWithLength(json.c_str(), json.size());
    const cJSON* size = root != nullptr ? cJSON_GetObjectItemCaseSensitive(root, "size") : nullptr;
    const cJSON* crc = root != nullptr ? cJSON_GetObjectItemCaseSensitive(root, "crc32") : nullptr;
    // A whole number of bytes that fits in a size_t on every target
    const bool validSize = cJSON_IsNumber(size) && std::isfinite(size->valuedouble) && size->valuedouble >= 1 &&
        size->valuedouble <= static_cast<double>(UINT32_MAX) && std::floor(size->valuedouble) == size->valuedouble;
    const bool valid = validSize && cJSON_IsString(crc) && parseHex(crc->valuestring, download.crc32);
    if (valid) {
        download.size = static_cast<size_t>(size->valuedouble);
    }
    cJSON_Delete(root);
    return valid;
}

bool isLanguagePackFor(const std::string& properties, const char* locale, uint32_t packId) {
    return findProperty(properties, "locale") == locale && packId != 0 && parseLanguagePackId(properties) == packId;
}

size_t estimateLanguagePackFontCacheSize(uint32_t glyphs, const std::vector<uint16_t>& sizes, uint8_t bpp) {
    size_t total = 0;
    for (const auto size : sizes) {
        // A glyph is about as large as the font size in both directions, plus its entry in the tables
        const size_t bitmapBytes = static_cast<size_t>(size) * size * bpp / 8;
        total += static_cast<size_t>(glyphs) * (bitmapBytes + 16);
    }
    // Room for glyphs that are wider than the font size
    return total + total / 5;
}

#ifdef TT_LANGUAGE_PACKS

namespace {

constexpr auto* TAG = "LanguagePack";
constexpr auto* CDN_FOLDER = "language-packs/";
constexpr auto* SYSTEM_DOMAIN = "tactility";
constexpr auto* CATALOG_EXTENSION = ".tlc";
constexpr auto* PROPERTIES_FILE_NAME = "pack.properties";
constexpr auto* VERSION_FILE_NAME = ".version";

#define SETUP_CATALOGS(locale) \
    { "setup", asset_languages_##locale##_setup_tlc, asset_languages_##locale##_setup_tlc_SIZE }, \
    { "wificonnect", asset_languages_##locale##_wificonnect_tlc, asset_languages_##locale##_wificonnect_tlc_SIZE }, \
    { "languagepack", asset_languages_##locale##_languagepack_tlc, asset_languages_##locale##_languagepack_tlc_SIZE }

constexpr SetupCatalog DE_DE_SETUP_CATALOGS[] = { SETUP_CATALOGS(de_DE) };
constexpr SetupCatalog ES_ES_SETUP_CATALOGS[] = { SETUP_CATALOGS(es_ES) };
constexpr SetupCatalog FR_FR_SETUP_CATALOGS[] = { SETUP_CATALOGS(fr_FR) };
constexpr SetupCatalog NL_NL_SETUP_CATALOGS[] = { SETUP_CATALOGS(nl_NL) };
constexpr SetupCatalog ZH_CN_SETUP_CATALOGS[] = { SETUP_CATALOGS(zh_CN) };
constexpr SetupCatalog ZH_TW_SETUP_CATALOGS[] = { SETUP_CATALOGS(zh_TW) };
constexpr SetupCatalog JA_JP_SETUP_CATALOGS[] = { SETUP_CATALOGS(ja_JP) };
constexpr SetupCatalog KO_KR_SETUP_CATALOGS[] = { SETUP_CATALOGS(ko_KR) };

#define PACK_LANGUAGE(language, locale, symbol, catalogs) \
    { settings::Language::language, locale, asset_languages_##symbol##_properties, catalogs, sizeof(catalogs) / sizeof(catalogs[0]) }

constexpr PackLanguage PACK_LANGUAGES[] = {
    PACK_LANGUAGE(de_DE, "de-DE", de_DE, DE_DE_SETUP_CATALOGS),
    PACK_LANGUAGE(es_ES, "es-ES", es_ES, ES_ES_SETUP_CATALOGS),
    PACK_LANGUAGE(fr_FR, "fr-FR", fr_FR, FR_FR_SETUP_CATALOGS),
    PACK_LANGUAGE(nl_NL, "nl-NL", nl_NL, NL_NL_SETUP_CATALOGS),
    PACK_LANGUAGE(zh_CN, "zh-CN", zh_CN, ZH_CN_SETUP_CATALOGS),
    PACK_LANGUAGE(zh_TW, "zh-TW", zh_TW, ZH_TW_SETUP_CATALOGS),
    PACK_LANGUAGE(ja_JP, "ja-JP", ja_JP, JA_JP_SETUP_CATALOGS),
    PACK_LANGUAGE(ko_KR, "ko-KR", ko_KR, KO_KR_SETUP_CATALOGS),
};

constexpr size_t PACK_LANGUAGE_COUNT = sizeof(PACK_LANGUAGES) / sizeof(PACK_LANGUAGES[0]);


struct CatalogState {
    Mutex mutex;
    /** Per entry of PACK_LANGUAGES: its system catalog, which must stay valid, or nullptr */
    uint8_t* systemCatalogs[PACK_LANGUAGE_COUNT] = {};
    /** Per entry of PACK_LANGUAGES: the id of the pack that its system catalog is from */
    uint32_t systemCatalogIds[PACK_LANGUAGE_COUNT] = {};
    /** Per entry of PACK_LANGUAGES: whether its Setup catalogs are available */
    bool setupLoaded[PACK_LANGUAGE_COUNT] = {};
    /** Per entry of PACK_LANGUAGES: its archive on the CDN, once its .json is downloaded */
    bool downloadLoaded[PACK_LANGUAGE_COUNT] = {};
    LanguagePackDownload downloads[PACK_LANGUAGE_COUNT] = {};
    LanguagePackInstalledListener installedListener = nullptr;
    /** Held while a pack is installed */
    Mutex installMutex;
};

CatalogState& catalogState() {
    static CatalogState* state = [] {
        auto* result = tt::newObject<CatalogState>();
        check(result != nullptr);
        mutex_construct(&result->mutex);
        mutex_construct(&result->installMutex);
        return result;
    }();
    return *state;
}

const PackLanguage* findPackLanguage(const char* locale) {
    for (const auto& entry : PACK_LANGUAGES) {
        if (strcmp(entry.locale, locale) == 0) {
            return &entry;
        }
    }
    return nullptr;
}

std::string getDataPath() {
    char dataPath[128];
    return paths_get_data_path(dataPath, sizeof(dataPath)) == ERROR_NONE ? std::string(dataPath) : std::string();
}

std::string getLanguagesDirectory() {
    const auto dataPath = getDataPath();
    return dataPath.empty() ? dataPath : dataPath + "/system/languages";
}

std::string getLanguageDirectory(const char* locale) {
    const auto directory = getLanguagesDirectory();
    return directory.empty() ? directory : directory + "/" + locale;
}

/** A plain file name, so an archive can't write outside of its folders */
bool isPlainFileName(const char* name) {
    return name[0] != '\0' && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && strchr(name, '/') == nullptr && strchr(name, '\\') == nullptr;
}

bool endsWith(const char* text, const char* suffix) {
    const size_t length = strlen(text);
    const size_t suffixLength = strlen(suffix);
    return length >= suffixLength && strcmp(text + length - suffixLength, suffix) == 0;
}

bool readFile(const std::string& path, std::string& text) {
    size_t size = 0;
    const auto data = file::readBinary(path, size);
    if (data == nullptr) {
        return false;
    }
    text.assign(reinterpret_cast<const char*>(data.get()), size);
    return true;
}

/** Deletes "<locale>.tlc" in the folder of every domain */
void deleteCatalogs(const char* locale) {
    const auto dataPath = getDataPath();
    if (dataPath.empty()) {
        return;
    }
    struct Search {
        std::string translations;
        const char* locale;
        std::vector<std::string> paths;
    } search { dataPath + "/system/translations", locale, {} };
    directory_list(search.translations.c_str(), &search, [](const DirectoryEntry* entry, void* context) {
        auto* search = static_cast<Search*>(context);
        if (entry->is_directory) {
            search->paths.push_back(search->translations + "/" + entry->name + "/" + search->locale + CATALOG_EXTENSION);
        }
    });
    for (const auto& path : search.paths) {
        if (file_exists(path.c_str())) {
            file_remove(path.c_str());
        }
    }
}

constexpr size_t TAR_BLOCK_SIZE = 512;

uint64_t parseTarOctal(const char* field, size_t length) {
    uint64_t value = 0;
    for (size_t i = 0; i < length && field[i] >= '0' && field[i] <= '7'; i++) {
        value = value * 8 + static_cast<uint64_t>(field[i] - '0');
    }
    return value;
}

/**
 * Checks that the archive is a complete ustar archive: whole blocks, valid headers, contents that fit and an end marker.
 * minitar reads a cut archive as one that ends there, skips damaged headers, and aborts on a block that is cut.
 */
bool isCompleteArchive(const std::string& path) {
    size_t size = 0;
    if (!cdn::getFileSize(path, size) || size == 0 || size % TAR_BLOCK_SIZE != 0) {
        return false;
    }
    FILE* stream = fopen(path.c_str(), "rb");
    if (stream == nullptr) {
        return false;
    }
    bool complete = false;
    uint8_t header[TAR_BLOCK_SIZE];
    size_t offset = 0;
    while (offset + TAR_BLOCK_SIZE <= size) {
        if (fseek(stream, static_cast<long>(offset), SEEK_SET) != 0 || fread(header, 1, sizeof(header), stream) != sizeof(header)) {
            break;
        }
        if (std::all_of(header, header + sizeof(header), [](uint8_t byte) { return byte == 0; })) {
            complete = true;
            break;
        }
        // The checksum is the sum of the header bytes with the checksum field as spaces
        uint64_t checksum = 0;
        for (size_t i = 0; i < sizeof(header); i++) {
            checksum += (i >= 148 && i < 156) ? ' ' : header[i];
        }
        const auto* fields = reinterpret_cast<const char*>(header);
        if (memcmp(fields + 257, "ustar", 5) != 0 || parseTarOctal(fields + 148, 8) != checksum) {
            break;
        }
        const uint64_t entrySize = parseTarOctal(fields + 124, 12);
        const uint64_t next = offset + TAR_BLOCK_SIZE + (entrySize + TAR_BLOCK_SIZE - 1) / TAR_BLOCK_SIZE * TAR_BLOCK_SIZE;
        if (next > size) {
            break;
        }
        offset = static_cast<size_t>(next);
    }
    fclose(stream);
    return complete;
}

/** @return whether a bit of @a stopBits is signalled, which stays signalled for the caller */
bool isStopRequested(TaskEventGroup* events, uint32_t stopBits) {
    uint32_t flags = 0;
    if (events == nullptr || stopBits == 0 || task_event_group_wait(events, stopBits, false, &flags, 0) != ERROR_NONE) {
        return false;
    }
    task_event_group_signal(events, flags & stopBits);
    return (flags & stopBits) != 0;
}

constexpr auto* STAGED_CATALOGS_FOLDER = "catalogs";

/**
 * Extracts the files of the archive to the staging folder: the catalogs to its "catalogs" folder, the font and
 * pack.properties to the folder itself. @return false when it failed or @a isStopped returned true
 */
bool extract(const LanguagePackInfo& info, const std::string& archivePath, const std::string& staging, const std::function<bool()>& isStopped) {
    if (!isCompleteArchive(archivePath)) {
        LOG_E(TAG, "%s is damaged or incomplete", archivePath.c_str());
        return false;
    }
    minitar archive {};
    if (minitar_open(archivePath.c_str(), &archive) != 0) {
        LOG_E(TAG, "Failed to open %s", archivePath.c_str());
        return false;
    }
    bool success = true;
    minitar_entry entry {};
    while (success && minitar_read_entry(&archive, &entry) == 0) {
        if (isStopped()) {
            success = false;
            break;
        }
        const char* name = entry.metadata.path;
        if (entry.metadata.type != MTAR_REGULAR || !isPlainFileName(name)) {
            LOG_E(TAG, "Unexpected entry %s in %s", name, archivePath.c_str());
            success = false;
            break;
        }
        std::string target;
        if (endsWith(name, CATALOG_EXTENSION)) {
            // The domain names a folder, so it must be a plain name too
            const std::string domain(name, strlen(name) - strlen(CATALOG_EXTENSION));
            if (!isPlainFileName(domain.c_str())) {
                LOG_E(TAG, "Unexpected entry %s in %s", name, archivePath.c_str());
                success = false;
                break;
            }
            target = file::getChildPath(file::getChildPath(staging, STAGED_CATALOGS_FOLDER), name);
        } else if (info.font == name || strcmp(name, PROPERTIES_FILE_NAME) == 0) {
            target = file::getChildPath(staging, name);
        } else {
            continue;
        }
        if (!file::findOrCreateParentDirectory(target, 0777) || !minitar_read_contents_to_file(&archive, &entry, target.c_str())) {
            LOG_E(TAG, "Failed to extract %s to %s", name, target.c_str());
            success = false;
        }
    }
    minitar_close(&archive);
    return success;
}

struct StorageSearch {
    std::string name;
    std::string path;
    const char* locale;
    uint32_t packId;
};

/** @return whether the archive is complete and its pack.properties is for the locale and the pack id */
bool isArchiveOfPack(const std::string& path, const char* locale, uint32_t packId) {
    if (!isCompleteArchive(path)) {
        return false;
    }
    minitar archive {};
    if (minitar_open(path.c_str(), &archive) != 0) {
        return false;
    }
    minitar_entry entry {};
    char properties[256] = {};
    bool matches = false;
    if (minitar_find_by_name(&archive, PROPERTIES_FILE_NAME, &entry) == 0 && entry.metadata.size < sizeof(properties)) {
        const size_t read = minitar_read_contents(&archive, &entry, properties, sizeof(properties) - 1);
        matches = isLanguagePackFor(std::string(properties, read), locale, packId);
    }
    minitar_close(&archive);
    return matches;
}

/**
 * @return languages/<locale>.tar on a mounted file system, or an empty string. An archive of another version, e.g. from
 * before a firmware update, is left out, so the pack is downloaded instead.
 */
std::string findOnStorage(const char* locale) {
    LanguagePackInfo info;
    if (!getLanguagePackInfo(locale, info)) {
        return "";
    }
    StorageSearch search { std::string(locale) + ".tar", {}, locale, info.packId };
    file_system_for_each_mounted(&search, [](FileSystem* fs, void* context) {
        auto* search = static_cast<StorageSearch*>(context);
        char mountPath[128];
        if (file_system_get_path(fs, mountPath, sizeof(mountPath)) != ERROR_NONE) {
            return true;
        }
        const auto path = std::string(mountPath) + "/languages/" + search->name;
        size_t size = 0;
        if (cdn::getFileSize(path, size) && size > 0 && isArchiveOfPack(path, search->locale, search->packId)) {
            search->path = path;
            return false;
        }
        return true;
    });
    return search.path;
}

/** The file system with the longest mount path that the path is in */
struct FileSystemMatch {
    const char* path;
    FileSystem* fs;
    size_t length;
};

FileSystem* findFileSystem(const std::string& path) {
    FileSystemMatch match { path.c_str(), nullptr, 0 };
    file_system_for_each_mounted(&match, [](FileSystem* fs, void* context) {
        auto* match = static_cast<FileSystemMatch*>(context);
        char mountPath[128];
        if (file_system_get_path(fs, mountPath, sizeof(mountPath)) != ERROR_NONE) {
            return true;
        }
        const size_t length = strlen(mountPath);
        const bool contains = strncmp(match->path, mountPath, length) == 0 && (match->path[length] == '/' || match->path[length] == '\0');
        if (contains && length >= match->length) {
            match->fs = fs;
            match->length = length;
        }
        return true;
    });
    return match.fs;
}

}

const PackLanguage* getPackLanguages(size_t& count) {
    count = PACK_LANGUAGE_COUNT;
    return PACK_LANGUAGES;
}

const char* getLanguagePackLocale(settings::Language language) {
    for (const auto& entry : PACK_LANGUAGES) {
        if (entry.language == language) {
            return entry.locale;
        }
    }
    return nullptr;
}

std::string getTranslationsDirectory(const char* domain) {
    const auto dataPath = getDataPath();
    return dataPath.empty() ? dataPath : dataPath + "/system/translations/" + domain;
}

std::string getLanguagePackFontPath(const char* locale) {
    LanguagePackInfo info;
    const auto directory = getLanguageDirectory(locale);
    if (directory.empty() || !getLanguagePackInfo(locale, info) || !info.hasFont()) {
        return "";
    }
    return file::getChildPath(directory, info.font);
}

bool getLanguagePackInfo(const char* locale, LanguagePackInfo& info) {
    info = {};
    const PackLanguage* language = findPackLanguage(locale);
    if (language == nullptr) {
        return false;
    }
    const std::string properties = reinterpret_cast<const char*>(language->properties);
    info.font = parseLanguagePackFont(properties);
    info.glyphs = parseLanguagePackGlyphs(properties);
    info.largeFont = parseLanguagePackLargeFont(properties);
    info.minFontSize = parseLanguagePackMinFontSize(properties);
    info.setupVersion = parseLanguagePackSetupVersion(properties);
    info.packId = parseLanguagePackId(properties);
    info.packFormat = parseLanguagePackFormat(properties);
    return info.packId != 0;
}

static std::string getCdnPath(const char* locale, uint32_t packId, const char* extension) {
    char name[32];
    snprintf(name, sizeof(name), "%s-%08lx%s", locale, static_cast<unsigned long>(packId), extension);
    return std::string("firmware-data/") + TT_VERSION + "/" + CDN_FOLDER + name;
}

error_t fetchLanguagePackDownload(const char* locale, TaskEventGroup* events, uint32_t stopBits) {
    const PackLanguage* language = findPackLanguage(locale);
    LanguagePackInfo info;
    if (language == nullptr || !getLanguagePackInfo(locale, info)) {
        return ERROR_UNDEFINED;
    }
    auto& state = catalogState();
    const size_t index = language - PACK_LANGUAGES;
    mutex_lock(&state.mutex);
    const bool loaded = state.downloadLoaded[index];
    mutex_unlock(&state.mutex);
    if (loaded) {
        return ERROR_NONE;
    }
    const auto directory = getLanguagesDirectory();
    if (directory.empty() || !file::findOrCreateDirectory(directory, 0777)) {
        return ERROR_UNDEFINED;
    }
    // A path of its own, as another call for the locale can download at the same time
    static std::atomic<uint32_t> fetchCount { 0 };
    const auto path = file::getChildPath(directory, std::string(locale) + "-" + std::to_string(++fetchCount) + ".json");
    const error_t error = cdn::download(getCdnPath(locale, info.packId, ".json"), path, events, stopBits);
    if (error != ERROR_NONE) {
        file_remove(path.c_str());
        return error;
    }
    std::string json;
    LanguagePackDownload download;
    const bool valid = readFile(path, json) && parseLanguagePackDownload(json, download);
    file_remove(path.c_str());
    if (!valid) {
        LOG_E(TAG, "The description of the %s language pack is invalid", locale);
        return ERROR_NOT_SUPPORTED;
    }
    mutex_lock(&state.mutex);
    state.downloads[index] = download;
    state.downloadLoaded[index] = true;
    mutex_unlock(&state.mutex);
    return ERROR_NONE;
}

bool getLanguagePackDownload(const char* locale, LanguagePackDownload& download) {
    const PackLanguage* language = findPackLanguage(locale);
    if (language == nullptr) {
        return false;
    }
    auto& state = catalogState();
    const size_t index = language - PACK_LANGUAGES;
    mutex_lock(&state.mutex);
    const bool loaded = state.downloadLoaded[index];
    if (loaded) {
        download = state.downloads[index];
    }
    mutex_unlock(&state.mutex);
    return loaded;
}

static std::string formatPackId(uint32_t packId) {
    char text[9];
    snprintf(text, sizeof(text), "%08lx", static_cast<unsigned long>(packId));
    return text;
}

bool isLanguagePackInstalled(const char* locale) {
    const auto directory = getLanguageDirectory(locale);
    LanguagePackInfo info;
    if (directory.empty() || !getLanguagePackInfo(locale, info)) {
        return false;
    }
    const auto versionPath = file::getChildPath(directory, VERSION_FILE_NAME);
    size_t size = 0;
    std::string version;
    // A pack that isn't installed is common, so it isn't reported as an error
    return cdn::getFileSize(versionPath, size) && readFile(versionPath, version) && version == formatPackId(info.packId);
}

bool isLanguagePackUsable(const char* locale) {
    const auto directory = getLanguageDirectory(locale);
    LanguagePackInfo info;
    if (directory.empty() || !getLanguagePackInfo(locale, info)) {
        return false;
    }
    // The marker is only written when everything was extracted
    const auto versionPath = file::getChildPath(directory, VERSION_FILE_NAME);
    const auto propertiesPath = file::getChildPath(directory, PROPERTIES_FILE_NAME);
    size_t size = 0;
    std::string properties;
    return cdn::getFileSize(versionPath, size) && readFile(propertiesPath, properties) &&
        findProperty(properties, "locale") == locale && parseLanguagePackFormat(properties) == info.packFormat;
}

uint32_t getInstalledLanguagePackId(const char* locale) {
    const auto directory = getLanguageDirectory(locale);
    std::string version;
    uint32_t id = 0;
    size_t size = 0;
    const auto versionPath = file::getChildPath(directory, VERSION_FILE_NAME);
    return !directory.empty() && cdn::getFileSize(versionPath, size) && readFile(versionPath, version) && parseHex(version, id) ? id : 0;
}

bool isLanguagePackOutdated(const char* locale) {
    return isLanguagePackUsable(locale) && !isLanguagePackInstalled(locale);
}

void setLanguagePackInstalledListener(LanguagePackInstalledListener listener) {
    auto& state = catalogState();
    mutex_lock(&state.mutex);
    state.installedListener = listener;
    mutex_unlock(&state.mutex);
}

bool hasLanguagePackSpace(size_t archiveSize, size_t fontCacheSize, uint64_t& neededBytes, uint64_t& freeBytes) {
    // The archive and its extracted files
    neededBytes = 2 * static_cast<uint64_t>(archiveSize) + fontCacheSize;
    freeBytes = 0;
    const auto dataPath = getDataPath();
    if (dataPath.empty()) {
        return false;
    }
    FileSystem* fs = findFileSystem(dataPath);
    uint64_t total = 0;
    if (fs == nullptr || file_system_get_usage(fs, &total, &freeBytes) != ERROR_NONE) {
        // The simulator has no usage for its folders
        LOG_W(TAG, "The free storage of %s is unknown", dataPath.c_str());
        freeBytes = 0;
        return true;
    }
    return freeBytes >= neededBytes;
}

bool isLanguagePackOnStorage(const char* locale) {
    return findPackLanguage(locale) != nullptr && !findOnStorage(locale).empty();
}

static error_t installLanguagePackLocked(const char* locale, TaskEventGroup* events, uint32_t stopBits, const std::function<void(size_t done, size_t total)>& onProgress);

error_t installLanguagePack(const char* locale, TaskEventGroup* events, uint32_t stopBits, const std::function<void(size_t done, size_t total)>& onProgress) {
    auto& state = catalogState();
    mutex_lock(&state.installMutex);
    // Another task can have installed it meanwhile
    const error_t result = isLanguagePackInstalled(locale) ? ERROR_NONE : installLanguagePackLocked(locale, events, stopBits, onProgress);
    mutex_unlock(&state.installMutex);
    if (result == ERROR_NONE) {
        mutex_lock(&state.mutex);
        const auto listener = state.installedListener;
        mutex_unlock(&state.mutex);
        if (listener != nullptr) {
            listener(locale);
        }
    }
    return result;
}

/** @return whether the file exists, isn't empty and can be read */
static bool isReadableFile(const std::string& path) {
    size_t size = 0;
    if (path.empty() || !cdn::getFileSize(path, size) || size == 0) {
        return false;
    }
    FILE* stream = fopen(path.c_str(), "rb");
    if (stream == nullptr) {
        return false;
    }
    fclose(stream);
    return true;
}

/** Writes the marker of an installed pack. @return false when it isn't completely on the storage */
static bool writeMarker(const std::string& path, const std::string& content) {
    FILE* stream = fopen(path.c_str(), "wb");
    if (stream == nullptr) {
        return false;
    }
    const bool written = fwrite(content.data(), 1, content.size(), stream) == content.size() && fflush(stream) == 0;
    return fclose(stream) == 0 && written;
}

enum class CommitResult {
    Done,
    /** Nothing of the installed pack was changed */
    NotStarted,
    /** The installed pack was partly replaced */
    Failed,
};

/**
 * Replaces the installed pack with the validated files of the staging folder. The old pack stops being installed when its
 * marker is deleted, which comes first, and the new one is installed when its marker is written, which comes last.
 */
static CommitResult commitStagedPack(const char* locale, const LanguagePackInfo& info, const std::string& staging, const std::string& directory) {
    const auto stagedCatalogs = file::getChildPath(staging, STAGED_CATALOGS_FOLDER);
    std::vector<std::string> names;
    const error_t listed = directory_list(stagedCatalogs.c_str(), &names, [](const DirectoryEntry* entry, void* context) {
        if (!entry->is_directory && endsWith(entry->name, CATALOG_EXTENSION)) {
            static_cast<std::vector<std::string>*>(context)->emplace_back(entry->name);
        }
    });
    if (listed != ERROR_NONE || names.empty()) {
        return CommitResult::NotStarted;
    }
    const auto versionPath = file::getChildPath(directory, VERSION_FILE_NAME);
    if (file_exists(versionPath.c_str()) && file_remove(versionPath.c_str()) != ERROR_NONE) {
        return CommitResult::NotStarted;
    }
    deleteCatalogs(locale);
    for (const auto& name : names) {
        const std::string domain(name, 0, name.size() - strlen(CATALOG_EXTENSION));
        const auto target = getTranslationsDirectory(domain.c_str()) + "/" + locale + CATALOG_EXTENSION;
        if (!file::findOrCreateParentDirectory(target, 0777) || file_move(file::getChildPath(stagedCatalogs, name).c_str(), target.c_str(), true) != ERROR_NONE) {
            LOG_E(TAG, "Failed to install %s", target.c_str());
            return CommitResult::Failed;
        }
    }
    directory_remove(stagedCatalogs.c_str());
    if (path_exists(directory.c_str()) && directory_remove_tree(directory.c_str()) != ERROR_NONE) {
        return CommitResult::Failed;
    }
    if (file_move(staging.c_str(), directory.c_str(), false) != ERROR_NONE) {
        LOG_E(TAG, "Failed to move %s to %s", staging.c_str(), directory.c_str());
        return CommitResult::Failed;
    }
    if (!writeMarker(file::getChildPath(directory, VERSION_FILE_NAME), formatPackId(info.packId))) {
        return CommitResult::Failed;
    }
    return CommitResult::Done;
}

static error_t installLanguagePackLocked(const char* locale, TaskEventGroup* events, uint32_t stopBits, const std::function<void(size_t done, size_t total)>& onProgress) {
    LanguagePackInfo info;
    const auto directory = getLanguageDirectory(locale);
    if (directory.empty() || !getLanguagePackInfo(locale, info) || !file::findOrCreateDirectory(getLanguagesDirectory(), 0777)) {
        return ERROR_UNDEFINED;
    }
    const auto archivePath = directory + ".tar";
    const auto storagePath = findOnStorage(locale);
    if (!storagePath.empty()) {
        // A pack on a card is checked by its pack.properties after it's extracted
        size_t size = 0;
        cdn::getFileSize(storagePath, size);
        if (onProgress) {
            onProgress(0, size);
        }
        uint32_t crc = 0;
        if (!cdn::getFileCrc32(storagePath, crc) || cdn::copyVerified(storagePath, archivePath, size, crc) != ERROR_NONE) {
            LOG_E(TAG, "Failed to copy %s", storagePath.c_str());
            return ERROR_UNDEFINED;
        }
        LOG_I(TAG, "Copied %s", storagePath.c_str());
        if (onProgress) {
            onProgress(size, size);
        }
    } else if (events == nullptr) {
        // A download waits on the event group
        LOG_E(TAG, "No %s language pack on a storage card", locale);
        return ERROR_RESOURCE;
    } else {
        error_t error = fetchLanguagePackDownload(locale, events, stopBits);
        if (error != ERROR_NONE) {
            return error;
        }
        LanguagePackDownload download;
        getLanguagePackDownload(locale, download);
        const auto cdnPath = getCdnPath(locale, info.packId, ".tar");
        LOG_I(TAG, "Downloading %s (%zu bytes)", cdnPath.c_str(), download.size);
        if (onProgress) {
            onProgress(0, download.size);
        }
        cdn::ProgressFn onDownloadProgress = nullptr;
        if (onProgress) {
            const size_t total = download.size;
            onDownloadProgress = [&onProgress, total](size_t bytes) { onProgress(std::min(bytes, total), total); };
        }
        error = cdn::downloadVerified(cdnPath, archivePath, download.size, download.crc32, events, stopBits, onDownloadProgress);
        if (error != ERROR_NONE) {
            return error;
        }
    }

    // The new pack is extracted and checked next to the installed one, which stays as it is until then
    const auto staging = directory + ".new";
    if (path_exists(staging.c_str())) {
        directory_remove_tree(staging.c_str());
    }
    std::string properties;
    const auto isStopped = [events, stopBits] { return isStopRequested(events, stopBits); };
    const bool extracted = file::findOrCreateDirectory(staging, 0777) && extract(info, archivePath, staging, isStopped) &&
        readFile(file::getChildPath(staging, PROPERTIES_FILE_NAME), properties);
    file_remove(archivePath.c_str());
    error_t result = ERROR_NONE;
    if (isStopped()) {
        result = ERROR_INVALID_STATE;
    } else if (!extracted) {
        result = ERROR_NOT_SUPPORTED;
    } else if (!isLanguagePackFor(properties, locale, info.packId) || parseLanguagePackFormat(properties) != info.packFormat) {
        LOG_E(TAG, "The archive isn't the %s language pack %s", locale, formatPackId(info.packId).c_str());
        result = ERROR_NOT_SUPPORTED;
    } else if (!isReadableFile(file::getChildPath(file::getChildPath(staging, STAGED_CATALOGS_FOLDER), std::string(SYSTEM_DOMAIN) + CATALOG_EXTENSION))) {
        // Every pack has the catalog of the system, which the language can't be shown without
        LOG_E(TAG, "The archive has no %s catalog", SYSTEM_DOMAIN);
        result = ERROR_NOT_SUPPORTED;
    } else if (info.hasFont() && !isReadableFile(file::getChildPath(staging, info.font))) {
        LOG_E(TAG, "The archive has no %s", info.font.c_str());
        result = ERROR_NOT_SUPPORTED;
    }
    if (result != ERROR_NONE) {
        directory_remove_tree(staging.c_str());
        return result;
    }
    const CommitResult committed = commitStagedPack(locale, info, staging, directory);
    if (committed != CommitResult::Done) {
        LOG_E(TAG, "Failed to install the %s language pack", locale);
        directory_remove_tree(staging.c_str());
        // A pack that was partly replaced is no longer installed, so what remains of it is removed
        if (committed == CommitResult::Failed) {
            directory_remove_tree(directory.c_str());
            deleteCatalogs(locale);
        }
        return ERROR_UNDEFINED;
    }
    LOG_I(TAG, "Installed the %s language pack", locale);
    return ERROR_NONE;
}

bool deleteLanguagePack(const char* locale) {
    const auto directory = getLanguageDirectory(locale);
    if (directory.empty()) {
        return false;
    }
    auto& state = catalogState();
    mutex_lock(&state.installMutex);
    // Without its marker the pack is no longer installed, so a cleanup that fails halfway can't leave it looking installed
    const auto versionPath = file::getChildPath(directory, VERSION_FILE_NAME);
    if (file_exists(versionPath.c_str()) && file_remove(versionPath.c_str()) != ERROR_NONE) {
        mutex_unlock(&state.installMutex);
        LOG_E(TAG, "Failed to delete the %s language pack", locale);
        return false;
    }
    deleteCatalogs(locale);
    const bool deleted = !path_exists(directory.c_str()) || directory_remove_tree(directory.c_str()) == ERROR_NONE;
    mutex_unlock(&state.installMutex);
    if (!deleted) {
        LOG_E(TAG, "Failed to delete the files of the %s language pack", locale);
        return false;
    }
    LOG_I(TAG, "Deleted the %s language pack", locale);
    return true;
}

static bool loadSystemCatalogLocked(const char* locale, size_t index, uint32_t packId);

bool loadLanguagePackCatalogs(const char* locale) {
    const PackLanguage* language = findPackLanguage(locale);
    if (language == nullptr) {
        return false;
    }
    auto& state = catalogState();
    const size_t index = language - PACK_LANGUAGES;
    // An install replaces the file, and two loads must not both register a catalog
    mutex_lock(&state.installMutex);
    const uint32_t packId = getInstalledLanguagePackId(locale);
    mutex_lock(&state.mutex);
    const bool loaded = state.systemCatalogs[index] != nullptr && state.systemCatalogIds[index] == packId;
    mutex_unlock(&state.mutex);
    const bool result = loaded || loadSystemCatalogLocked(locale, index, packId);
    mutex_unlock(&state.installMutex);
    return result;
}

static bool loadSystemCatalogLocked(const char* locale, size_t index, uint32_t packId) {
    auto& state = catalogState();
    const auto path = getTranslationsDirectory(SYSTEM_DOMAIN) + "/" + locale + CATALOG_EXTENSION;
    size_t size = 0;
    if (!cdn::getFileSize(path, size) || size == 0) {
        LOG_E(TAG, "No catalog at %s", path.c_str());
        return false;
    }
    const MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    auto* data = static_cast<uint8_t*>(memory_alloc_with_policy(size, &policy));
    if (data == nullptr) {
        return false;
    }
    FILE* stream = fopen(path.c_str(), "rb");
    const bool read = stream != nullptr && fread(data, 1, size, stream) == size;
    if (stream != nullptr) {
        fclose(stream);
    }
    // A catalog of an older pack is replaced. Its memory is never freed, as strings from it can still be in use.
    if (!read || localisation_replace_system_catalog(locale, data, size) != ERROR_NONE) {
        LOG_E(TAG, "Failed to load %s", path.c_str());
        memory_free(data);
        return false;
    }
    mutex_lock(&state.mutex);
    state.systemCatalogs[index] = data;
    state.systemCatalogIds[index] = packId;
    mutex_unlock(&state.mutex);
    return true;
}

void loadLanguageSetupCatalogs(const char* locale) {
    const PackLanguage* language = findPackLanguage(locale);
    if (language == nullptr) {
        return;
    }
    auto& state = catalogState();
    mutex_lock(&state.mutex);
    state.setupLoaded[language - PACK_LANGUAGES] = true;
    mutex_unlock(&state.mutex);
}

void addLanguageSetupCatalogs(L10nDomain* domain, const char* name) {
    auto& state = catalogState();
    mutex_lock(&state.mutex);
    for (size_t i = 0; i < PACK_LANGUAGE_COUNT; i++) {
        if (!state.setupLoaded[i]) {
            continue;
        }
        const auto& language = PACK_LANGUAGES[i];
        for (size_t c = 0; c < language.setupCatalogCount; c++) {
            const auto& catalog = language.setupCatalogs[c];
            if (strcmp(catalog.domain, name) == 0 && localisation_domain_add_catalog(domain, language.locale, catalog.data, catalog.size) != ERROR_NONE) {
                LOG_E(TAG, "Failed to add the %s Setup catalog of %s", language.locale, name);
            }
        }
    }
    mutex_unlock(&state.mutex);
}

#endif

}
