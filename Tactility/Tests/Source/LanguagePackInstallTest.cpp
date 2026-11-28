#include "doctest.h"

#include <Tactility/CdnFile.h>
#include <Tactility/i18n/AppTranslations.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/settings/Language.h>

#include <tactility/filesystem/file_system.h>
#include <tactility/paths.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <vector>
#include <string>

using namespace tt;

#ifdef TT_LANGUAGE_PACKS

namespace {

/** A folder that is registered as a mounted file system, like an SD card */
struct StorageCard {
    std::string path;
    bool mounted = true;
    FileSystem* fs = nullptr;

    explicit StorageCard(const std::string& folder) : path(folder) {
        static const FileSystemApi api = {
            .mount = [](void* data) {
                static_cast<StorageCard*>(data)->mounted = true;
                return ERROR_NONE;
            },
            .unmount = [](void* data) {
                static_cast<StorageCard*>(data)->mounted = false;
                return ERROR_NONE;
            },
            .is_mounted = [](void* data) { return static_cast<StorageCard*>(data)->mounted; },
            .get_path = [](void* data, char* out_path, size_t out_path_size) {
                const auto* card = static_cast<StorageCard*>(data);
                if (card->path.size() + 1 > out_path_size) {
                    return ERROR_BUFFER_OVERFLOW;
                }
                strcpy(out_path, card->path.c_str());
                return ERROR_NONE;
            },
            .get_usage = nullptr,
        };
        fs = file_system_add("test_card", &api, this);
    }

    ~StorageCard() {
        file_system_unmount(fs);
        file_system_remove(fs);
    }
};

/** A ustar archive with the files, in their order */
std::string makeTar(const std::vector<std::pair<std::string, std::string>>& files) {
    std::string archive;
    for (const auto& [name, content] : files) {
        char header[512] = {};
        strncpy(header, name.c_str(), 99);
        snprintf(header + 100, 8, "%07o", 0644);
        snprintf(header + 108, 8, "%07o", 0);
        snprintf(header + 116, 8, "%07o", 0);
        snprintf(header + 124, 12, "%011o", static_cast<unsigned>(content.size()));
        snprintf(header + 136, 12, "%011o", 0);
        header[156] = '0';
        memcpy(header + 257, "ustar", 6);
        memcpy(header + 263, "00", 2);
        // The checksum is calculated with the checksum field as spaces
        memset(header + 148, ' ', 8);
        unsigned checksum = 0;
        for (const char byte : header) {
            checksum += static_cast<unsigned char>(byte);
        }
        snprintf(header + 148, 8, "%06o", checksum);
        archive.append(header, sizeof(header));
        archive += content;
        archive.append((512 - content.size() % 512) % 512, '\0');
    }
    // The end of the archive, padded like tar does
    archive.append(1024, '\0');
    archive.append((10240 - archive.size() % 10240) % 10240, '\0');
    return archive;
}

void writeFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream file(path, std::ios::binary);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
}

struct PackTest {
    std::filesystem::path root;
    std::string rootPath;

    explicit PackTest(const char* name) : root(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "card" / "languages");
        // The override must stay valid while it's set
        rootPath = (root / "root").string();
        paths_set_root_path_override(rootPath.c_str());
    }

    ~PackTest() {
        paths_set_root_path_override(nullptr);
        std::filesystem::remove_all(root);
    }
};

}

/** The pack.properties of the pack that the firmware expects */
std::string getPackProperties(const char* locale) {
    i18n::LanguagePackInfo info;
    REQUIRE(i18n::getLanguagePackInfo(locale, info));
    char text[64];
    snprintf(text, sizeof(text), "locale=%s\npack_id=%08lx\n", locale, static_cast<unsigned long>(info.packId));
    return text;
}

TEST_CASE("installLanguagePack installs a pack from a storage card and deleteLanguagePack removes it") {
    PackTest test("tactility_language_pack_test");
    writeFile(test.root / "card" / "languages" / "nl-NL.tar", makeTar({
        { "files.tlc", "files" },
        { "pack.properties", getPackProperties("nl-NL") },
        { "tactility.tlc", "tactility" },
    }));
    {
        StorageCard card((test.root / "card").string());
        CHECK(i18n::isLanguagePackOnStorage("nl-NL"));
        CHECK_FALSE(i18n::isLanguagePackInstalled("nl-NL"));
        CHECK_EQ(i18n::installLanguagePack("nl-NL", nullptr, 0), ERROR_NONE);
    }
    CHECK(i18n::isLanguagePackInstalled("nl-NL"));
    const auto catalog = std::filesystem::path(i18n::getTranslationsDirectory("tactility")) / "nl-NL.tlc";
    CHECK(std::filesystem::exists(catalog));
    CHECK(std::filesystem::exists(std::filesystem::path(i18n::getTranslationsDirectory("files")) / "nl-NL.tlc"));
    // The archive is deleted after it was extracted
    CHECK_FALSE(std::filesystem::exists(test.root / "root" / "tactility" / "system" / "languages" / "nl-NL.tar"));

    CHECK(i18n::deleteLanguagePack("nl-NL"));
    CHECK_FALSE(i18n::isLanguagePackInstalled("nl-NL"));
    CHECK_FALSE(std::filesystem::exists(catalog));
}

TEST_CASE("A pack of another id stays usable with the same format, and isn't with another format") {
    PackTest test("tactility_language_pack_outdated_test");
    writeFile(test.root / "card" / "languages" / "nl-NL.tar", makeTar({
        { "pack.properties", getPackProperties("nl-NL") },
        { "tactility.tlc", "tactility" },
    }));
    {
        StorageCard card((test.root / "card").string());
        REQUIRE_EQ(i18n::installLanguagePack("nl-NL", nullptr, 0), ERROR_NONE);
    }
    CHECK(i18n::isLanguagePackUsable("nl-NL"));
    CHECK_FALSE(i18n::isLanguagePackOutdated("nl-NL"));
    i18n::LanguagePackInfo info;
    REQUIRE(i18n::getLanguagePackInfo("nl-NL", info));
    CHECK_EQ(i18n::getInstalledLanguagePackId("nl-NL"), info.packId);

    // As after a firmware update with other translations
    const auto directory = test.root / "root" / "tactility" / "system" / "languages" / "nl-NL";
    REQUIRE(std::filesystem::exists(directory / ".version"));
    writeFile(directory / ".version", "00000001");
    CHECK_FALSE(i18n::isLanguagePackInstalled("nl-NL"));
    CHECK(i18n::isLanguagePackUsable("nl-NL"));
    CHECK(i18n::isLanguagePackOutdated("nl-NL"));
    CHECK(settings::isLanguageAvailable(settings::Language::nl_NL, true));

    // A pack of another format can't be used
    writeFile(directory / "pack.properties", "locale=nl-NL\npack_id=00000001\npack_format=999\n");
    CHECK_FALSE(i18n::isLanguagePackUsable("nl-NL"));
    CHECK_FALSE(i18n::isLanguagePackOutdated("nl-NL"));
    CHECK(i18n::deleteLanguagePack("nl-NL"));
}

TEST_CASE("installLanguagePack rejects a pack with another id or locale") {
    PackTest test("tactility_language_pack_version_test");
    for (const std::string& properties : { std::string("locale=nl-NL\npack_id=00000001\n"), getPackProperties("de-DE") }) {
        CAPTURE(properties);
        writeFile(test.root / "card" / "languages" / "nl-NL.tar", makeTar({
            { "pack.properties", properties },
            { "tactility.tlc", "tactility" },
        }));
        StorageCard card((test.root / "card").string());
        CHECK_EQ(i18n::installLanguagePack("nl-NL", nullptr, 0), ERROR_NOT_SUPPORTED);
        CHECK_FALSE(i18n::isLanguagePackInstalled("nl-NL"));
        CHECK_FALSE(std::filesystem::exists(std::filesystem::path(i18n::getTranslationsDirectory("tactility")) / "nl-NL.tlc"));
    }
}

#endif

TEST_CASE("Every domain of Translations is opened by an app or stays open") {
    std::set<std::string> mapped;
    size_t count = 0;
    const auto* translations = i18n::getAppTranslations(count);
    for (size_t i = 0; i < count; i++) {
        for (const char* domain : translations[i].domains) {
            if (domain != nullptr) {
                mapped.insert(domain);
            }
        }
    }
    const auto* permanent = i18n::getPermanentDomains(count);
    for (size_t i = 0; i < count; i++) {
        mapped.insert(permanent[i]);
    }
    for (const auto& entry : std::filesystem::directory_iterator(std::string(TACTILITY_TEST_DATA_DIR) + "/../Translations")) {
        const auto name = entry.path().filename().string();
        // The shared catalog is a system catalog, and the packs folder holds the characters of the fonts
        if (!entry.is_directory() || name == "tactility" || name == "packs") {
            continue;
        }
        CAPTURE(name);
        CHECK(mapped.count(name) == 1);
    }
}
