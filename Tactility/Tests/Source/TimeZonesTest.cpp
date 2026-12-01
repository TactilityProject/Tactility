#include "doctest.h"

#include <Tactility/settings/Time.h>
#include <Tactility/settings/TimePrivate.h>
#include <Tactility/settings/TimeZones.h>

#include <tactility/paths.h>
#include <tactility/preferences.h>

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

using namespace tt::settings;

namespace {

struct Entry {
    std::string name;
    std::string code;
};

std::vector<Entry> readAll(std::string_view csv) {
    std::vector<Entry> entries;
    forEachTimeZone(csv, [&entries](const std::string& name, const std::string& code) {
        entries.push_back({ name, code });
        return true;
    });
    return entries;
}

std::vector<Entry> readFirmwareTimeZones() {
    std::vector<Entry> entries;
    forEachTimeZone([&entries](const std::string& name, const std::string& code) {
        entries.push_back({ name, code });
        return true;
    });
    return entries;
}

std::string codeOf(const std::string& name) {
    std::string code;
    CHECK_MESSAGE(findTimeZoneCode(name, code), name);
    return code;
}

/** @return the offset from UTC in hours at @a timestamp, with @a code as TZ */
long utcOffsetHours(const std::string& code, time_t timestamp) {
    const char* previous = getenv("TZ");
    const std::string saved = previous != nullptr ? previous : "";
    setenv("TZ", code.c_str(), 1);
    tzset();
    tm local {};
    localtime_r(&timestamp, &local);
    if (previous != nullptr) {
        setenv("TZ", saved.c_str(), 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
    return local.tm_gmtoff / 3600;
}

/** A root path in a scratch directory, with the folder of the time settings */
struct DataRoot {
    std::filesystem::path root;
    std::string rootPath;

    DataRoot() : root(std::filesystem::temp_directory_path() / "tactility-timezones-test") {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "tactility" / "settings");
        rootPath = root.string();
        paths_set_root_path_override(rootPath.c_str());
    }

    ~DataRoot() {
        paths_set_root_path_override(nullptr);
        std::filesystem::remove_all(root);
    }

    std::string settingsPath() const {
        return (root / "tactility" / "settings" / "time.properties").string();
    }

    /** @param[in] version the tzdata version, or NULL to save it like older firmwares did */
    void saveTimeZone(const char* name, const char* code, const char* version) const {
        Preferences* preferences = preferences_open(settingsPath().c_str());
        REQUIRE(preferences != nullptr);
        preferences_put_string(preferences, "tz_name", name);
        preferences_put_string(preferences, "tz_code", code);
        if (version != nullptr) {
            preferences_put_string(preferences, "tz_version", version);
        }
        preferences_close(preferences);
    }

    std::string getString(const char* key) const {
        Preferences* preferences = preferences_open(settingsPath().c_str());
        REQUIRE(preferences != nullptr);
        char value[64] = "";
        preferences_opt_string(preferences, key, value, sizeof(value));
        preferences_close(preferences);
        return value;
    }

    bool hasKey(const char* key) const {
        Preferences* preferences = preferences_open(settingsPath().c_str());
        REQUIRE(preferences != nullptr);
        const bool has = preferences_has_string(preferences, key);
        preferences_close(preferences);
        return has;
    }
};

}

TEST_CASE("parseTimeZoneEntry reads the name and the code") {
    std::string name;
    std::string code;
    CHECK(parseTimeZoneEntry("\"Europe/Amsterdam\",\"CET-1CEST,M3.5.0,M10.5.0/3\"\n", name, code));
    CHECK_EQ(name, "Europe/Amsterdam");
    CHECK_EQ(code, "CET-1CEST,M3.5.0,M10.5.0/3");

    // The last line can lack a line ending, and files edited on Windows have CRLF
    CHECK(parseTimeZoneEntry("\"Etc/UTC\",\"UTC0\"", name, code));
    CHECK_EQ(name, "Etc/UTC");
    CHECK_EQ(code, "UTC0");
    CHECK(parseTimeZoneEntry("\"Asia/Tokyo\",\"JST-9\"\r\n", name, code));
    CHECK_EQ(name, "Asia/Tokyo");
    CHECK_EQ(code, "JST-9");
}

TEST_CASE("parseTimeZoneEntry rejects lines that aren't entries") {
    std::string name = "unchanged";
    std::string code = "unchanged";
    CHECK_FALSE(parseTimeZoneEntry("", name, code));
    CHECK_FALSE(parseTimeZoneEntry("\n", name, code));
    CHECK_FALSE(parseTimeZoneEntry("Europe/Amsterdam,CET-1", name, code));
    CHECK_FALSE(parseTimeZoneEntry("\"Europe/Amsterdam\"", name, code));
    CHECK_FALSE(parseTimeZoneEntry("\"\",\"CET-1\"", name, code));
    CHECK_FALSE(parseTimeZoneEntry("\"Europe/Amsterdam\",\"\"", name, code));
    CHECK_EQ(name, "unchanged");
    CHECK_EQ(code, "unchanged");
}

TEST_CASE("forEachTimeZone visits every entry and skips other lines") {
    const auto entries = readAll("\"A/One\",\"UTC0\"\n\ngarbage\n\"B/Two\",\"EST5\"");
    REQUIRE_EQ(entries.size(), 2);
    CHECK_EQ(entries[0].name, "A/One");
    CHECK_EQ(entries[1].name, "B/Two");
    CHECK_EQ(entries[1].code, "EST5");
}

TEST_CASE("forEachTimeZone stops when the visitor returns false") {
    int visits = 0;
    forEachTimeZone("\"A/One\",\"UTC0\"\n\"B/Two\",\"EST5\"\n", [&visits](const std::string&, const std::string&) {
        visits++;
        return false;
    });
    CHECK_EQ(visits, 1);
}

TEST_CASE("timezones.csv has an entry on every line, with unique names") {
    const auto entries = readFirmwareTimeZones();
    CHECK_GT(entries.size(), 400);
    std::set<std::string> names;
    for (const auto& entry : entries) {
        CHECK_MESSAGE(names.insert(entry.name).second, entry.name);
        CHECK_MESSAGE(entry.code.find('"') == std::string::npos, entry.name);
        // The time zone settings store names in a buffer of 64 bytes
        CHECK_MESSAGE(entry.name.size() < 64, entry.name);
        CHECK_MESSAGE(entry.code.size() < 64, entry.name);
    }
}

TEST_CASE("timezones.csv has the rules of tzdata 2026e") {
    // Canada: British Columbia (2026b), Alberta (2026c), the Northwest Territories (2026d) and Manitoba (2026e)
    CHECK_EQ(codeOf("America/Vancouver"), "MST7");
    CHECK_EQ(codeOf("America/Edmonton"), "CST6");
    CHECK_EQ(codeOf("America/Inuvik"), "CST6");
    CHECK_EQ(codeOf("America/Winnipeg"), "EST5");
    // Morocco moved to permanent +00
    CHECK_EQ(codeOf("Africa/Casablanca"), "<+00>0");
    CHECK_EQ(codeOf("America/Asuncion"), "<-03>3");
    CHECK_EQ(codeOf("Europe/Chisinau"), "EET-2EEST,M3.5.0/3,M10.5.0/4");
    // Unchanged
    CHECK_EQ(codeOf("America/Toronto"), "EST5EDT,M3.2.0,M11.1.0");
    CHECK_EQ(codeOf("Europe/London"), "GMT0BST,M3.5.0/1,M10.5.0");
}

TEST_CASE("timezones.csv has the current names that a time zone lookup returns") {
    CHECK_EQ(codeOf("Europe/Kyiv"), codeOf("Europe/Kiev"));
    CHECK_EQ(codeOf("America/Ciudad_Juarez"), "MST7MDT,M3.2.0,M11.1.0");
    CHECK_EQ(codeOf("America/Coyhaique"), "<-03>3");
    CHECK_EQ(codeOf("Asia/Qostanay"), "<+05>-5");
    CHECK_EQ(codeOf("Pacific/Kanton"), "<+13>-13");
}

TEST_CASE("findTimeZoneCode doesn't find unknown names") {
    std::string code = "unchanged";
    CHECK_FALSE(findTimeZoneCode("Atlantis/Capital", code));
    CHECK_FALSE(findTimeZoneCode("", code));
    CHECK_EQ(code, "unchanged");
}

TEST_CASE("there is no time zone name or code when none is set") {
    DataRoot root;
    CHECK_FALSE(hasTimeZone());
    CHECK_EQ(getTimeZoneName(), "");
    CHECK_EQ(getTimeZoneCode(), "");
}

TEST_CASE("time zone codes give the right offset from UTC") {
    // 2027-01-15 and 2027-07-15 at 12:00 UTC
    constexpr time_t WINTER = 1800014400;
    constexpr time_t SUMMER = 1815652800;
    CHECK_EQ(utcOffsetHours(codeOf("Europe/Amsterdam"), WINTER), 1);
    CHECK_EQ(utcOffsetHours(codeOf("Europe/Amsterdam"), SUMMER), 2);
    CHECK_EQ(utcOffsetHours(codeOf("America/Winnipeg"), WINTER), -5);
    CHECK_EQ(utcOffsetHours(codeOf("America/Winnipeg"), SUMMER), -5);
    CHECK_EQ(utcOffsetHours(codeOf("America/Vancouver"), WINTER), -7);
    CHECK_EQ(utcOffsetHours(codeOf("Australia/Sydney"), WINTER), 11);
    CHECK_EQ(utcOffsetHours(codeOf("Australia/Sydney"), SUMMER), 10);
}

TEST_CASE("getTimeZoneDatabaseVersion reads the first line") {
    CHECK_EQ(getTimeZoneDatabaseVersion("# version 2026e\n\"Etc/UTC\",\"UTC0\"\n"), "2026e");
    CHECK_EQ(getTimeZoneDatabaseVersion("# version 2026e\r\n"), "2026e");
    CHECK_EQ(getTimeZoneDatabaseVersion("# version 2026e"), "2026e");
    CHECK_EQ(getTimeZoneDatabaseVersion("\"Etc/UTC\",\"UTC0\"\n"), "");
    CHECK_EQ(getTimeZoneDatabaseVersion(""), "");
}

TEST_CASE("timezones.csv has a tzdata version") {
    CHECK_EQ(getTimeZoneDatabaseVersion(), "2026e");
}

TEST_CASE("initTimeZone updates a time zone that was saved without a version") {
    DataRoot root;
    root.saveTimeZone("America/Winnipeg", "CST6CDT,M3.2.0,M11.1.0", nullptr);
    initTimeZone();
    CHECK_EQ(getTimeZoneName(), "America/Winnipeg");
    CHECK_EQ(getTimeZoneCode(), "EST5");
    CHECK_EQ(root.getString("tz_version"), "2026e");
}

TEST_CASE("initTimeZone updates a time zone that was saved with another version") {
    DataRoot root;
    root.saveTimeZone("America/Winnipeg", "CST6CDT,M3.2.0,M11.1.0", "2026a");
    initTimeZone();
    CHECK_EQ(getTimeZoneCode(), "EST5");
    CHECK_EQ(root.getString("tz_version"), "2026e");
}

TEST_CASE("initTimeZone doesn't look up a time zone that was saved with the current version") {
    DataRoot root;
    root.saveTimeZone("America/Winnipeg", "TEST3", "2026e");
    initTimeZone();
    CHECK_EQ(getTimeZoneCode(), "TEST3");
}

TEST_CASE("initTimeZone removes a time zone that isn't known") {
    DataRoot root;
    root.saveTimeZone("Custom/Zone", "ABC-3", "2026a");
    initTimeZone();
    CHECK_FALSE(hasTimeZone());
    CHECK_FALSE(root.hasKey("tz_code"));
    CHECK_FALSE(root.hasKey("tz_version"));
    CHECK_EQ(getTimeZoneName(), "");
    CHECK_EQ(getTimeZoneCode(), "");
}

TEST_CASE("initTimeZone saves nothing without a time zone") {
    DataRoot root;
    initTimeZone();
    CHECK_FALSE(hasTimeZone());
    CHECK_FALSE(root.hasKey("tz_version"));
}

TEST_CASE("setTimeZone saves the name with its code and the version") {
    DataRoot root;
    setTimeZone("Europe/Kyiv");
    CHECK(hasTimeZone());
    CHECK_EQ(getTimeZoneName(), "Europe/Kyiv");
    CHECK_EQ(getTimeZoneCode(), "EET-2EEST,M3.5.0/3,M10.5.0/4");
    CHECK_EQ(root.getString("tz_version"), "2026e");
}
