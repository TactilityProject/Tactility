// SPDX-License-Identifier: Apache-2.0
#include <app_hub/app_hub.h>
#include <app_hub/app_hub_catalog.h>
#include <app_hub/module.h>

#include <app/manifest.h>
#include <app/package_manifest.h>

#include <tactility/log.h>
#include <tactility/paths.h>

#include <json/Reader.hpp>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <tactility/string/Format.hpp>
#include <cstdlib>
#include <string_view>

constexpr auto* TAG = "app_hub_catalog";
constexpr auto* BASE_URL = "https://cdn.tactilityproject.org/apps";

std::string app_hub_catalog_get_catalog_folder(const std::string& channel, const std::string& version) {
    const auto number = version.substr(0, version.find('-'));
    const auto major_end = number.find('.');
    const auto major = number.substr(0, major_end);
    if (major == "0" && major_end != std::string::npos) {
        const auto minor_end = number.find('.', major_end + 1);
        return tt::string::format("%s/%s", channel.c_str(), number.substr(0, minor_end).c_str());
    }
    return tt::string::format("%s/%s", channel.c_str(), major.c_str());
}

static const char* catalog_channel = "develop";

void app_hub_configure_catalog(const char* channel) {
    catalog_channel = channel;
}

static std::string get_catalog_folder() {
    return app_hub_catalog_get_catalog_folder(catalog_channel, TT_VERSION);
}

static const char* certificate_pem = "";

void app_hub_configure_certificate(const char* pem) {
    certificate_pem = pem;
}

const char* app_hub_catalog_get_certificate() {
    return certificate_pem;
}

const char* app_hub_catalog_get_official_url() {
    return BASE_URL;
}

std::string app_hub_catalog_get_page_url(const std::string& base_url, int32_t page, const std::string& locale) {
    if (!locale.empty()) {
        return tt::string::format("%s/%s/list-%s-%s-%ld.json", base_url.c_str(), get_catalog_folder().c_str(), app_hub_catalog_get_platform(), locale.c_str(), static_cast<long>(page));
    }
    return tt::string::format("%s/%s/list-%s-%ld.json", base_url.c_str(), get_catalog_folder().c_str(), app_hub_catalog_get_platform(), static_cast<long>(page));
}

std::string app_hub_catalog_pick_locale(const std::vector<std::string>& locales, const char* locale) {
    if (locale == nullptr || locale[0] == '\0') {
        return "";
    }
    const std::string_view tag(locale);
    if (std::ranges::find(locales, tag) != locales.end()) {
        return std::string(tag);
    }
    const auto language = tag.substr(0, tag.find('-'));
    if (std::ranges::find(locales, language) != locales.end()) {
        return std::string(language);
    }
    return "";
}

std::string app_hub_catalog_get_download_url(const std::string& base_url, const std::string& file) {
    return tt::string::format("%s/%s/%s", base_url.c_str(), get_catalog_folder().c_str(), file.c_str());
}

std::string app_hub_catalog_get_catalog_file(const std::string& base_url) {
    // 64-bit FNV-1a
    uint64_t hash = 0xcbf29ce484222325;
    for (const char character : base_url) {
        hash = (hash ^ static_cast<unsigned char>(character)) * 0x100000001b3;
    }
    return tt::string::format("catalog-%08lx%08lx.txt", static_cast<unsigned long>(hash >> 32), static_cast<unsigned long>(hash & 0xffffffff));
}

std::string app_hub_catalog_get_details_file(const std::string& id) {
    return id + ".json";
}

std::string app_hub_catalog_get_icon_file(const std::string& id, int32_t version_code, bool mono) {
    return id + "-" + std::to_string(version_code) + (mono ? "-icon-mono.svg" : "-icon.svg");
}

namespace {

/** Limits for values of a downloaded list, so its size can't exhaust the memory */
constexpr size_t MAX_TEXT_LENGTH = 4096;
constexpr size_t MAX_LIST_ITEMS = 64;
constexpr size_t READ_BUFFER_SIZE = 256;

/** Reads a JSON file in a buffer of READ_BUFFER_SIZE */
class JsonFile {
    FILE* file;
    char buffer[READ_BUFFER_SIZE];
    json::Reader reader_;
    const char* path;

public:
    explicit JsonFile(const char* path) :
        file(fopen(path, "rb")),
        reader_(json::Source::file(file), buffer, sizeof(buffer)),
        path(path) {}

    ~JsonFile() {
        if (file != nullptr) {
            fclose(file);
        }
    }

    JsonFile(const JsonFile&) = delete;
    JsonFile& operator=(const JsonFile&) = delete;

    bool isOpen() const { return file != nullptr; }
    json::Reader& reader() { return reader_; }

    /** @return true when the whole file was valid and every read succeeded */
    bool finish() {
        if (!reader_.finish()) {
            LOG_E(TAG, "Failed to parse %s: %s at %zu", path, reader_.errorMessage(), reader_.offset());
            return false;
        }
        return true;
    }
};

/** Reads a string and keeps at most its first @a max_length bytes. Another type of value is left for the reader to skip. */
bool read_text(json::Reader& reader, std::string& text, size_t max_length, bool* truncated = nullptr) {
    return reader.peek() == json::Type::String && reader.readTruncated(text, max_length, truncated);
}

bool read_version_code(json::Reader& reader, int32_t& version_code) {
    // Read as a double, because a fraction or a value that is out of range makes the reader fail for an integer type
    double value;
    if (reader.peek() != json::Type::Number || !reader.read(value) || value < 0 || value > INT32_MAX) {
        return false;
    }
    version_code = static_cast<int32_t>(value);
    return version_code == value;
}

/** @return false when the entry isn't valid. The rest of the list can still be read, unless the reader has an error. */
bool parse_entry(json::Reader& reader, AppHubCatalogEntry& entry) {
    enum : uint8_t { ID = 1, VERSION = 2, NAME = 4, DESCRIPTION = 8, ALL = 15 };
    if (reader.peek() != json::Type::Object) {
        return false;
    }
    uint8_t found = 0;
    std::string_view key;
    reader.enterObject();
    while (reader.nextKey(key)) {
        if (key == "id") {
            bool truncated = false;
            // The id is used in file names and URLs
            const bool valid = read_text(reader, entry.id, PACKAGE_MANIFEST_ID_LENGTH, &truncated) && !truncated &&
                entry.id.find('\0') == std::string::npos && app_manifest_id_is_valid(entry.id.c_str());
            found |= valid ? ID : 0;
        } else if (key == "version") {
            found |= read_version_code(reader, entry.version_code) ? VERSION : 0;
        } else if (key == "name") {
            found |= read_text(reader, entry.name, APP_HUB_NAME_MAX_LENGTH) ? NAME : 0;
        } else if (key == "description") {
            found |= read_text(reader, entry.short_description, APP_HUB_SHORT_DESCRIPTION_MAX_LENGTH) ? DESCRIPTION : 0;
        } else if (key == "icon" && reader.peek() == json::Type::Bool) {
            // Optional: only present for apps without an icon
            reader.read(entry.has_icon);
        }
    }
    return !reader.hasError() && found == ALL;
}

struct Translation {
    std::string locale;
    std::string text;
};

/** Reads an object of locale to translation */
bool read_translations(json::Reader& reader, std::vector<Translation>& translations) {
    std::string_view key;
    reader.enterObject();
    while (reader.nextKey(key)) {
        if (translations.size() >= MAX_LIST_ITEMS) {
            return false;
        }
        auto& translation = translations.emplace_back();
        translation.locale = key;
        reader.read(translation.text, MAX_TEXT_LENGTH);
    }
    return !reader.hasError();
}

bool parse_details(json::Reader& reader, AppHubCatalogDetails& details, const char* locale) {
    enum : uint8_t { DESCRIPTION = 1, VERSION_NAME = 2, TARGET_SDK = 4, FILE_NAME = 8, PLATFORMS = 16, ALL = 31 };
    uint8_t found = 0;
    std::vector<Translation> translations;
    std::string_view key;
    reader.enterObject();
    while (reader.nextKey(key)) {
        if (key == "appDescription") {
            found |= reader.read(details.description, MAX_TEXT_LENGTH) ? DESCRIPTION : 0;
        } else if (key == "appVersionName") {
            found |= reader.read(details.version_name, MAX_TEXT_LENGTH) ? VERSION_NAME : 0;
        } else if (key == "targetSdk") {
            found |= reader.read(details.target_sdk, MAX_TEXT_LENGTH) ? TARGET_SDK : 0;
        } else if (key == "file") {
            found |= reader.read(details.file, MAX_TEXT_LENGTH) ? FILE_NAME : 0;
        } else if (key == "targetPlatforms") {
            found |= reader.readArray(details.target_platforms, MAX_LIST_ITEMS, MAX_TEXT_LENGTH) ? PLATFORMS : 0;
        } else if (key == "requiresDeviceId") {
            // Optional: absent when the app has no such requirement
            reader.readArray(details.requires_device_id, MAX_LIST_ITEMS, MAX_TEXT_LENGTH);
        } else if (key == "requiresRam") {
            reader.read(details.requires_ram);
        } else if (key == "appDescriptionTranslations") {
            if (!read_translations(reader, translations)) {
                LOG_E(TAG, "appDescriptionTranslations is invalid");
                return false;
            }
        }
    }
    if (reader.hasError() || found != ALL) {
        return false;
    }
    std::vector<std::string> locales;
    for (const auto& translation : translations) {
        locales.push_back(translation.locale);
    }
    const std::string picked = app_hub_catalog_pick_locale(locales, locale);
    for (const auto& translation : translations) {
        if (!picked.empty() && translation.locale == picked) {
            details.description = translation.text;
            break;
        }
    }
    return true;
}

} // namespace

namespace {

constexpr char FIELD_SEPARATOR = '\t';
constexpr size_t FIELD_COUNT = 5;
// Bounds the stack buffer of a reader. The limits of parse_entry() keep every line below it.
constexpr size_t LINE_MAX_SIZE = 512;
static_assert(PACKAGE_MANIFEST_ID_LENGTH + APP_HUB_NAME_MAX_LENGTH + APP_HUB_SHORT_DESCRIPTION_MAX_LENGTH + 32 < LINE_MAX_SIZE);

/** Control characters, such as the field separator, can't be in a catalog line */
void append_text(std::string& line, const std::string& text) {
    for (const char character : text) {
        line += (static_cast<unsigned char>(character) < ' ') ? ' ' : character;
    }
    line += FIELD_SEPARATOR;
}

void format_entry(const AppHubCatalogEntry& entry, std::string& line) {
    line.clear();
    append_text(line, entry.id);
    line += std::to_string(entry.version_code) + FIELD_SEPARATOR;
    append_text(line, entry.name);
    append_text(line, entry.short_description);
    line += entry.has_icon ? '1' : '0';
    line += '\n';
}

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        const size_t end = text.find(separator, start);
        if (end == std::string_view::npos) {
            parts.emplace_back(text.substr(start));
            return parts;
        }
        parts.emplace_back(text.substr(start, end - start));
        start = end + 1;
    }
}

bool parse_line(std::string_view line, AppHubCatalogEntry& entry) {
    const auto fields = split(line, FIELD_SEPARATOR);
    if (fields.size() != FIELD_COUNT) {
        return false;
    }
    char* end = nullptr;
    const long version_code = strtol(fields[1].c_str(), &end, 10);
    if (fields[1].empty() || *end != '\0') {
        return false;
    }
    entry.id = fields[0];
    entry.version_code = static_cast<int32_t>(version_code);
    entry.name = fields[2];
    entry.short_description = fields[3];
    entry.has_icon = fields[4] != "0";
    return true;
}

} // namespace

bool app_hub_catalog_append_page(const char* json_path, const char* catalog_path, int32_t& page_count) {
    JsonFile json(json_path);
    if (!json.isOpen()) {
        LOG_E(TAG, "Failed to read %s", json_path);
        return false;
    }
    FILE* file = fopen(catalog_path, "ab");
    if (file == nullptr) {
        LOG_E(TAG, "Failed to open %s", catalog_path);
        return false;
    }

    // Entries are written while the list is read, so the list is never in memory as a whole
    auto& reader = json.reader();
    bool success = true;
    bool has_apps = false;
    page_count = 0;
    std::string line;
    std::string_view key;
    reader.enterObject();
    while (success && reader.nextKey(key)) {
        if (key == "pageCount") {
            reader.read(page_count);
        } else if (key == "apps") {
            has_apps = reader.enterArray();
            while (success && reader.nextItem()) {
                AppHubCatalogEntry entry;
                if (!parse_entry(reader, entry)) {
                    // An error of the reader ends the loop and fails the page
                    LOG_W(TAG, "Skipped an invalid entry %s", entry.id.c_str());
                    continue;
                }
                format_entry(entry, line);
                if (fwrite(line.data(), 1, line.size(), file) != line.size()) {
                    LOG_E(TAG, "Failed to write %s", catalog_path);
                    success = false;
                }
            }
        }
    }
    success = success && json.finish();
    if (success && !has_apps) {
        LOG_E(TAG, "apps is missing");
        success = false;
    }
    if (success && page_count < 1) {
        LOG_E(TAG, "pageCount is invalid");
        success = false;
    }
    return (fclose(file) == 0) && success;
}

bool app_hub_catalog_read_locales(const char* json_path, std::vector<std::string>& locales) {
    locales.clear();
    JsonFile json(json_path);
    if (!json.isOpen()) {
        LOG_E(TAG, "Failed to read %s", json_path);
        return false;
    }
    auto& reader = json.reader();
    std::string_view key;
    reader.enterObject();
    while (reader.nextKey(key)) {
        // Optional: only present when the repository has translated lists
        if (key == "locales") {
            reader.readArray(locales, MAX_LIST_ITEMS, MAX_TEXT_LENGTH);
        }
    }
    if (!json.finish()) {
        locales.clear();
        return false;
    }
    return true;
}

bool app_hub_catalog_read_details(const char* json_path, AppHubCatalogDetails& details, const char* locale) {
    JsonFile json(json_path);
    if (!json.isOpen()) {
        LOG_E(TAG, "Failed to read %s", json_path);
        return false;
    }
    const bool parsed = parse_details(json.reader(), details, locale);
    return json.finish() && parsed;
}

bool app_hub_catalog_for_each(const char* catalog_path, AppHubCatalogVisitor visitor, void* context) {
    FILE* file = fopen(catalog_path, "rb");
    if (file == nullptr) {
        return false;
    }
    bool success = true;
    char line[LINE_MAX_SIZE];
    while (fgets(line, sizeof(line), file) != nullptr) {
        const size_t length = strlen(line);
        AppHubCatalogEntry entry;
        if (length == 0 || line[length - 1] != '\n' || !parse_line(std::string_view(line, length - 1), entry)) {
            LOG_E(TAG, "Malformed catalog %s", catalog_path);
            success = false;
            break;
        }
        if (!visitor(entry, context)) {
            break;
        }
    }
    if (ferror(file) != 0) {
        LOG_E(TAG, "Failed to read %s", catalog_path);
        success = false;
    }
    fclose(file);
    return success;
}

bool app_hub_catalog_exclude_icon_files(const char* catalog_path, tt::std::vector<tt::std::string>& files) {
    return app_hub_catalog_for_each(catalog_path, [](const AppHubCatalogEntry& entry, void* context) {
        auto& files = *static_cast<tt::std::vector<tt::std::string>*>(context);
        const std::string icon = app_hub_catalog_get_icon_file(entry.id, entry.version_code, false);
        const std::string mono_icon = app_hub_catalog_get_icon_file(entry.id, entry.version_code, true);
        std::erase_if(files, [&](const tt::std::string& file) { return file == icon.c_str() || file == mono_icon.c_str(); });
        return true;
    }, &files);
}

bool app_hub_catalog_find(const char* catalog_path, const char* id, AppHubCatalogEntry& entry) {
    struct Search {
        const char* id;
        AppHubCatalogEntry& entry;
        bool found;
    } search { id, entry, false };
    app_hub_catalog_for_each(catalog_path, [](const AppHubCatalogEntry& candidate, void* context) {
        auto* search = static_cast<Search*>(context);
        if (candidate.id != search->id) {
            return true;
        }
        search->entry = candidate;
        search->found = true;
        return false;
    }, &search);
    return search.found;
}

const char* app_hub_catalog_get_platform() {
#ifdef ESP_PLATFORM
    return CONFIG_IDF_TARGET;
#else
    // Same name as the folder of the app binary that the POSIX app loader looks for
    return TACTILITY_POSIX_PLATFORM;
#endif
}

bool app_hub_catalog_is_compatible(const AppHubCatalogDetails& entry) {
    // An empty list means that the app supports every platform
    if (!entry.target_platforms.empty() &&
        std::ranges::find(entry.target_platforms, std::string_view(app_hub_catalog_get_platform())) == entry.target_platforms.end()) {
        return false;
    }

    // Same device and RAM rules as for installed packages
    PackageManifest package {};
    std::string device_ids;
    for (const auto& device_id : entry.requires_device_id) {
        if (!device_ids.empty()) {
            device_ids += ',';
        }
        device_ids += device_id;
    }
    if (device_ids.size() >= sizeof(package.requires_device_id)) {
        LOG_W(TAG, "requiresDeviceId too long");
        return false;
    }
    strcpy(package.requires_device_id, device_ids.c_str());
    if (entry.target_sdk.size() >= sizeof(package.target_sdk)) {
        LOG_W(TAG, "targetSdk too long");
        return false;
    }
    strcpy(package.target_sdk, entry.target_sdk.c_str());
    if (entry.requires_ram < 0 || entry.requires_ram > UINT8_MAX) {
        LOG_W(TAG, "Invalid requiresRam %d", static_cast<int>(entry.requires_ram));
        return false;
    }
    package.requires_ram = static_cast<uint8_t>(entry.requires_ram);
    return app_package_manifest_is_compatible(&package);
}
