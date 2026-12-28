#include "doctest.h"

#include <wifi/private/wifi_service.h>
#include <wifi/wifi_settings.h>

#include <crypt/crypt.h>
#include <tactility/paths.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include <unistd.h>

namespace {

const char* TEST_ROOT = "/tmp/tactility_wifi_settings_test";

struct Fixture {
    Fixture() {
        std::filesystem::remove_all(TEST_ROOT);
        paths_set_root_path_override(TEST_ROOT);
    }

    ~Fixture() {
        std::filesystem::remove_all(TEST_ROOT);
    }
};

std::filesystem::path getDirectory() {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(paths_get_data_path(path, sizeof(path)), ERROR_NONE);
    return std::filesystem::path(path) / "service" / WIFI_SERVICE_ID;
}

std::set<std::string> getFileNames() {
    std::set<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(getDirectory())) {
        names.insert(entry.path().filename().string());
    }
    return names;
}

std::set<std::string> getSavedSsids() {
    std::set<std::string> ssids;
    wifi_settings_for_each(&ssids, [](const char* ssid, void* context) {
        static_cast<std::set<std::string>*>(context)->insert(ssid);
        return true;
    });
    return ssids;
}

error_t save(const std::string& ssid, const std::string& password) {
    WifiApSettings settings {};
    strcpy(settings.ssid, ssid.c_str());
    strcpy(settings.password, password.c_str());
    settings.auto_connect = true;
    settings.channel = 6;
    return wifi_settings_save(&settings);
}

/** Encrypts a password of up to 16 characters like the settings do */
std::string encrypt(const std::string& ssid, const std::string& password) {
    uint8_t iv[16];
    uint8_t input[16] = {};
    uint8_t output[16];
    memcpy(input, password.data(), password.size());
    crypt_get_iv(ssid.data(), ssid.size(), iv);
    REQUIRE_EQ(crypt_encrypt(iv, input, output, sizeof(input)), 0);
    std::string hex;
    for (const uint8_t byte : output) {
        char digits[3];
        snprintf(digits, sizeof(digits), "%02x", byte);
        hex += digits;
    }
    return hex;
}

void writeFile(const std::string& name, const std::string& content) {
    std::ofstream(getDirectory() / name) << content;
}

void checkSettings(const std::string& ssid, const std::string& password, bool autoConnect, int32_t channel) {
    CAPTURE(ssid);
    WifiApSettings settings {};
    CHECK(wifi_settings_contains(ssid.c_str()));
    REQUIRE_EQ(wifi_settings_load(ssid.c_str(), &settings), ERROR_NONE);
    CHECK_EQ(std::string(settings.ssid), ssid);
    CHECK_EQ(std::string(settings.password), password);
    CHECK_EQ(settings.auto_connect, autoConnect);
    CHECK_EQ(settings.channel, channel);
}

} // namespace

// Files are converted once per process, so this is the first test that uses the settings
TEST_CASE("files that are named after the network are converted") {
    Fixture fixture;
    std::filesystem::create_directories(getDirectory());
    writeFile("Home.ap.properties", "ssid=Home\npassword=" + encrypt("Home", "password1") + "\nautoConnect=false\nchannel=11\n");
    writeFile("Open.ap.properties", "ssid=Open\npassword=\n");
    // The properties format trims the spaces of a value
    writeFile(" Space .ap.properties", "ssid=Space\npassword=" + encrypt(" Space ", "password2") + "\nautoConnect=true\nchannel=0\n");
    // FAT kept the name of the file when a network with other casing was saved
    writeFile("case.ap.properties", "ssid=CASE\npassword=" + encrypt("CASE", "password3") + "\nautoConnect=true\nchannel=0\n");
    // This name looks like a converted one
    writeFile("ap-41.ap.properties", "ssid=ap-41\npassword=\nautoConnect=true\nchannel=0\n");
    writeFile("Replaced.ap.properties", "ssid=Replaced\npassword=\nautoConnect=true\nchannel=1\n");
    writeFile("ap-5265706c61636564.properties", "password=\nautoConnect=true\nchannel=2\n");
    writeFile("invalid.ap.properties", "password=\n");
    // An interrupted replacement left only the previous file
    writeFile("Old.ap.properties.tt_old", "ssid=Old\npassword=\nautoConnect=true\nchannel=3\n");
    writeFile("settings.properties", "enableOnBoot=true\n");

    // Files that can't be written are converted later
    std::filesystem::permissions(getDirectory(), std::filesystem::perms::owner_write, std::filesystem::perm_options::remove);
    // The root user can write anyway
    if (geteuid() != 0) {
        CHECK_FALSE(wifi_settings_contains("Home"));
    }
    std::filesystem::permissions(getDirectory(), std::filesystem::perms::owner_write, std::filesystem::perm_options::add);

    CHECK_EQ(getSavedSsids(), std::set<std::string> { "Home", "Open", " Space ", "CASE", "ap-41", "Replaced", "Old" });
    checkSettings("Home", "password1", false, 11);
    checkSettings("Open", "", true, 0);
    checkSettings(" Space ", "password2", true, 0);
    checkSettings("CASE", "password3", true, 0);
    checkSettings("ap-41", "", true, 0);
    checkSettings("Replaced", "", true, 2);
    checkSettings("Old", "", true, 3);
    CHECK_FALSE(wifi_settings_contains("case"));

    CHECK_EQ(getFileNames(), std::set<std::string> {
        "ap-486f6d65.properties",
        "ap-4f70656e.properties",
        "ap-20537061636520.properties",
        "ap-43415345.properties",
        "ap-61702d3431.properties",
        "ap-5265706c61636564.properties",
        "ap-4f6c64.properties",
        "invalid.ap.properties",
        "settings.properties"
    });
}

TEST_CASE("removing a network removes its file that wasn't converted, and no other one") {
    Fixture fixture;
    REQUIRE_EQ(save("case", "password1"), ERROR_NONE);
    writeFile("case.ap.properties", "ssid=CASE\npassword=\n");
    CHECK_EQ(wifi_settings_remove("case"), ERROR_NONE);
    CHECK_EQ(getFileNames(), std::set<std::string> { "case.ap.properties" });
    CHECK_EQ(wifi_settings_remove("CASE"), ERROR_NONE);
    CHECK(getFileNames().empty());
    CHECK_EQ(wifi_settings_remove("CASE"), ERROR_NOT_FOUND);
}

TEST_CASE("a network name can have any character") {
    Fixture fixture;
    const std::string names[] = {
        "Home",
        "HOME",
        "with/slash",
        "../escape",
        ":*?\"<>|\\",
        " spaces ",
        "line\nchannel=9",
        "caf\xc3\xa9 \xff",
        "settings",
        std::string(WIFI_SETTINGS_SSID_LIMIT, 'x')
    };
    for (const auto& name : names) {
        CHECK_FALSE(wifi_settings_contains(name.c_str()));
        CHECK_EQ(save(name, "password " + name.substr(0, 10)), ERROR_NONE);
    }
    CHECK_EQ(getSavedSsids(), std::set<std::string>(std::begin(names), std::end(names)));
    CHECK_EQ(getFileNames().size(), std::size(names));
    for (const auto& name : names) {
        checkSettings(name, "password " + name.substr(0, 10), true, 6);
    }

    CHECK_EQ(wifi_settings_remove("../escape"), ERROR_NONE);
    CHECK_EQ(wifi_settings_remove("../escape"), ERROR_NOT_FOUND);
    CHECK_FALSE(wifi_settings_contains("../escape"));
    CHECK_EQ(getSavedSsids().size(), std::size(names) - 1);
}

TEST_CASE("names that are empty or too long are refused") {
    Fixture fixture;
    const std::string too_long(WIFI_SETTINGS_SSID_LIMIT + 1, 'x');
    WifiApSettings settings {};
    CHECK_EQ(wifi_settings_save(&settings), ERROR_INVALID_ARGUMENT);
    CHECK_FALSE(wifi_settings_contains(""));
    CHECK_FALSE(wifi_settings_contains(too_long.c_str()));
    CHECK_EQ(wifi_settings_load("", &settings), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(wifi_settings_load(too_long.c_str(), &settings), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(wifi_settings_remove(too_long.c_str()), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("the auto-connect setting is changed without the other settings") {
    Fixture fixture;
    REQUIRE_EQ(save("Home", "password"), ERROR_NONE);
    const uint32_t revision = wifi_settings_get_access_points_revision();
    CHECK_EQ(wifi_settings_set_auto_connect("Home", false), ERROR_NONE);
    CHECK_NE(wifi_settings_get_access_points_revision(), revision);
    checkSettings("Home", "password", false, 6);
    CHECK_EQ(wifi_settings_set_auto_connect("Other", false), ERROR_NOT_FOUND);
}

TEST_CASE("provisioning files are imported once") {
    Fixture fixture;
    REQUIRE_EQ(save("Saved", "password"), ERROR_NONE);
    const auto directory = getDirectory().parent_path().parent_path() / "provisioning";
    std::filesystem::create_directories(directory);
    std::ofstream(directory / "a.ap.properties") << "ssid=New/Name\npassword=secret123\nautoConnect=false\nchannel=3\nautoRemovePropertiesFile=true\n";
    std::ofstream(directory / "b.ap.properties") << "ssid=Saved\npassword=other\n";
    std::ofstream(directory / "c.ap.properties") << "password=no name\n";
    std::ofstream(directory / "d.txt") << "ssid=Text\n";

    wifi_provisioning_import();
    CHECK_EQ(getSavedSsids(), std::set<std::string> { "New/Name", "Saved" });
    checkSettings("New/Name", "secret123", false, 3);
    checkSettings("Saved", "password", true, 6);
    CHECK_FALSE(std::filesystem::exists(directory / "a.ap.properties"));
    CHECK(std::filesystem::exists(directory / "b.ap.properties"));
}
