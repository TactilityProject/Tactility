// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/package_manifest.h>
#include <app/private/package_manifest_parsing.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

struct FirmwareVersion {
    unsigned major = 0;
    unsigned minor = 0;
    unsigned patch = 0;
};

FirmwareVersion firmware_version() {
    FirmwareVersion version;
    REQUIRE_EQ(sscanf(TT_VERSION, "%u.%u.%u", &version.major, &version.minor, &version.patch), 3);
    return version;
}

std::string make_version(unsigned major, unsigned minor, unsigned patch) {
    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

std::map<std::string, std::string> minimal_v3_properties() {
    return {
        { "manifest.version", "0.3" },
        { "id", "test.package" },
        { "version.name", "1.0.0" },
        { "version.code", "1" },
        { "target.sdk", "0.8.0" },
        { "app.0.id", "test.package.app" },
        { "app.0.name", "App" },
        { "app.0.binary", "app" },
    };
}

error_t parse(const std::map<std::string, std::string>& properties, PackageManifest& package) {
    AppManifestBinding bindings[1];
    return package_manifest_parse_v3(properties, package, bindings, 1);
}

error_t parse_app_flags(const std::map<std::string, std::string>& properties, uint8_t& out_flags) {
    PackageManifest package {};
    AppManifestBinding bindings[1] {};
    const error_t result = package_manifest_parse_v3(properties, package, bindings, 1);
    out_flags = bindings[0].manifest.flags;
    return result;
}

} // namespace

TEST_CASE("package manifest v3: requires.ram defaults to 0") {
    PackageManifest package {};
    REQUIRE_EQ(parse(minimal_v3_properties(), package), ERROR_NONE);
    CHECK_EQ(package.requires_ram, 0);
}

TEST_CASE("package manifest v3: requires.ram parses whole megabytes with an M suffix") {
    auto properties = minimal_v3_properties();
    properties["requires.ram"] = "2M";
    PackageManifest package {};
    REQUIRE_EQ(parse(properties, package), ERROR_NONE);
    CHECK_EQ(package.requires_ram, 2);
}

TEST_CASE("package manifest v3: an invalid requires.ram rejects the manifest") {
    for (const char* value : { "2", "2m", "M", "256M", "-1M", "2MB", "" }) {
        CAPTURE(value);
        auto properties = minimal_v3_properties();
        properties["requires.ram"] = value;
        PackageManifest package {};
        CHECK_EQ(parse(properties, package), ERROR_INVALID_ARGUMENT);
    }
}

TEST_CASE("package manifest v3: cleanup defaults to disabled") {
    uint8_t flags = 0xFF;
    REQUIRE_EQ(parse_app_flags(minimal_v3_properties(), flags), ERROR_NONE);
    CHECK_EQ(flags & APP_MANIFEST_FLAG_CLEANUP, 0);
}

TEST_CASE("package manifest v3: cleanup=true sets the cleanup flag") {
    auto properties = minimal_v3_properties();
    properties["app.0.cleanup"] = "true";
    uint8_t flags = 0;
    REQUIRE_EQ(parse_app_flags(properties, flags), ERROR_NONE);
    CHECK_NE(flags & APP_MANIFEST_FLAG_CLEANUP, 0);

    properties["app.0.cleanup"] = "false";
    REQUIRE_EQ(parse_app_flags(properties, flags), ERROR_NONE);
    CHECK_EQ(flags & APP_MANIFEST_FLAG_CLEANUP, 0);
}

TEST_CASE("package manifest v3: an invalid cleanup rejects the manifest") {
    auto properties = minimal_v3_properties();
    properties["app.0.cleanup"] = "yes";
    uint8_t flags = 0;
    CHECK_EQ(parse_app_flags(properties, flags), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("package manifest v3: category is other by default and when it's unknown") {
    auto properties = minimal_v3_properties();
    const auto get_category = [&properties] {
        PackageManifest package {};
        AppManifestBinding bindings[1] {};
        REQUIRE_EQ(package_manifest_parse_v3(properties, package, bindings, 1), ERROR_NONE);
        return bindings[0].manifest.menu_category;
    };
    CHECK_EQ(get_category(), APP_MENU_CATEGORY_OTHER);
    properties["app.0.category"] = "games";
    CHECK_EQ(get_category(), APP_MENU_CATEGORY_GAMES);
    properties["app.0.category"] = "system";
    CHECK_EQ(get_category(), APP_MENU_CATEGORY_SYSTEM);
    properties["app.0.category"] = "electronics";
    CHECK_EQ(get_category(), APP_MENU_CATEGORY_ELECTRONICS);
    properties["app.0.category"] = "holograms";
    CHECK_EQ(get_category(), APP_MENU_CATEGORY_OTHER);
}

TEST_CASE("package manifest v3: singleInstance sets its flag") {
    auto properties = minimal_v3_properties();
    uint8_t flags = 0xFF;
    REQUIRE_EQ(parse_app_flags(properties, flags), ERROR_NONE);
    CHECK_EQ(flags & APP_MANIFEST_FLAG_SINGLE_INSTANCE, 0);

    properties["app.0.singleInstance"] = "true";
    REQUIRE_EQ(parse_app_flags(properties, flags), ERROR_NONE);
    CHECK_NE(flags & APP_MANIFEST_FLAG_SINGLE_INSTANCE, 0);

    properties["app.0.singleInstance"] = "yes";
    CHECK_EQ(parse_app_flags(properties, flags), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("package manifest compatibility: requires_device_id must list this device, if set") {
    PackageManifest package {};
    strcpy(package.target_sdk, TT_VERSION);
    CHECK(app_package_manifest_is_compatible(&package));

    strcpy(package.requires_device_id, CONFIG_TT_DEVICE_ID);
    CHECK(app_package_manifest_is_compatible(&package));

    strcpy(package.requires_device_id, "other-device," CONFIG_TT_DEVICE_ID);
    CHECK(app_package_manifest_is_compatible(&package));

    strcpy(package.requires_device_id, "other-device");
    CHECK_FALSE(app_package_manifest_is_compatible(&package));

    // A listed id that only starts with this device's id is a different device
    strcpy(package.requires_device_id, CONFIG_TT_DEVICE_ID "-v2");
    CHECK_FALSE(app_package_manifest_is_compatible(&package));
}

TEST_CASE("package manifest compatibility: requires_ram must fit in total RAM") {
    PackageManifest package {};
    strcpy(package.target_sdk, TT_VERSION);
    package.requires_ram = 1;
    CHECK(app_package_manifest_is_compatible(&package));
}

TEST_CASE("package manifest compatibility: target_sdk can't be newer than the firmware") {
    const auto firmware = firmware_version();
    PackageManifest package {};
    strcpy(package.target_sdk, TT_VERSION);
    CHECK(app_package_manifest_is_compatible(&package));

    // The tag is ignored
    strcpy(package.target_sdk, make_version(firmware.major, firmware.minor, firmware.patch).c_str());
    CHECK(app_package_manifest_is_compatible(&package));

    strcpy(package.target_sdk, "99.0.0");
    CHECK_FALSE(app_package_manifest_is_compatible(&package));

    strcpy(package.target_sdk, make_version(firmware.major, firmware.minor + 1, 0).c_str());
    CHECK_FALSE(app_package_manifest_is_compatible(&package));

    // Patch releases don't change the SDK
    strcpy(package.target_sdk, make_version(firmware.major, firmware.minor, firmware.patch + 1).c_str());
    CHECK(app_package_manifest_is_compatible(&package));

    strcpy(package.target_sdk, "latest");
    CHECK_FALSE(app_package_manifest_is_compatible(&package));
}

TEST_CASE("package manifest compatibility: target_sdk must have the major version of the firmware, or major and minor before 1.0.0") {
    const auto firmware = firmware_version();
    PackageManifest package {};
    if (firmware.major == 0) {
        if (firmware.minor > 0) {
            strcpy(package.target_sdk, make_version(0, firmware.minor - 1, 0).c_str());
            CHECK_FALSE(app_package_manifest_is_compatible(&package));
        }
        strcpy(package.target_sdk, make_version(0, firmware.minor, 0).c_str());
        CHECK(app_package_manifest_is_compatible(&package));
    } else {
        strcpy(package.target_sdk, make_version(firmware.major - 1, 0, 0).c_str());
        CHECK_FALSE(app_package_manifest_is_compatible(&package));
        strcpy(package.target_sdk, make_version(firmware.major, 0, 0).c_str());
        CHECK(app_package_manifest_is_compatible(&package));
    }
}

TEST_CASE("package manifest compatibility: target_platforms must list this platform, if set") {
    PackageManifest package {};
    strcpy(package.target_sdk, TT_VERSION);
    CHECK(app_package_manifest_is_compatible(&package));

    strcpy(package.target_platforms, "other-platform");
    CHECK_FALSE(app_package_manifest_is_compatible(&package));

    strcpy(package.target_platforms, "all");
    CHECK(app_package_manifest_is_compatible(&package));

#ifdef ESP_PLATFORM
    strcpy(package.target_platforms, "other-platform," CONFIG_IDF_TARGET);
    CHECK(app_package_manifest_is_compatible(&package));
#endif
}

TEST_CASE("package manifest v3: target.platforms is optional") {
    PackageManifest package {};
    REQUIRE_EQ(parse(minimal_v3_properties(), package), ERROR_NONE);
    CHECK_EQ(std::string(package.target_platforms), "");

    auto properties = minimal_v3_properties();
    properties["target.platforms"] = "esp32,esp32s3";
    REQUIRE_EQ(parse(properties, package), ERROR_NONE);
    CHECK_EQ(std::string(package.target_platforms), "esp32,esp32s3");
}

namespace {

error_t parse_module_binaries(const std::map<std::string, std::string>& properties, std::vector<std::string>& out_binaries) {
    return package_manifest_parse_module_binaries_v3(properties, out_binaries);
}

} // namespace

TEST_CASE("package manifest v3: no module entries yields an empty list") {
    std::vector<std::string> binaries { "stale" };
    REQUIRE_EQ(parse_module_binaries(minimal_v3_properties(), binaries), ERROR_NONE);
    CHECK(binaries.empty());
}

TEST_CASE("package manifest v3: module binaries are returned in index order") {
    auto properties = minimal_v3_properties();
    properties["module.0.binary"] = "first";
    properties["module.1.binary"] = "second.v2";
    std::vector<std::string> binaries;
    REQUIRE_EQ(parse_module_binaries(properties, binaries), ERROR_NONE);
    REQUIRE_EQ(binaries.size(), 2);
    CHECK_EQ(binaries[0], "first");
    CHECK_EQ(binaries[1], "second.v2");
}

TEST_CASE("package manifest v3: module entries do not count as apps") {
    auto properties = minimal_v3_properties();
    properties["module.0.binary"] = "first";
    PackageManifest package {};
    REQUIRE_EQ(parse(properties, package), ERROR_NONE);
    CHECK_EQ(package.app_manifest_count, 1);
}

TEST_CASE("package manifest v3: a gap in module entries rejects the manifest") {
    auto properties = minimal_v3_properties();
    properties["module.0.binary"] = "first";
    properties["module.2.binary"] = "third";
    std::vector<std::string> binaries;
    CHECK_EQ(parse_module_binaries(properties, binaries), ERROR_INVALID_ARGUMENT);
}

TEST_CASE("package manifest v3: an invalid module binary name rejects the manifest") {
    for (const char* value : { "", "a/b", "a b", "../x" }) {
        CAPTURE(value);
        auto properties = minimal_v3_properties();
        properties["module.0.binary"] = value;
        std::vector<std::string> binaries;
        CHECK_EQ(parse_module_binaries(properties, binaries), ERROR_INVALID_ARGUMENT);
    }
}

TEST_CASE("package manifest v3: extensions default to none") {
    PackageManifest package {};
    AppManifestBinding bindings[1];
    bindings[0].extensions[0] = 'x';
    REQUIRE_EQ(package_manifest_parse_v3(minimal_v3_properties(), package, bindings, 1), ERROR_NONE);
    CHECK_EQ(std::string(bindings[0].extensions), "");
}

TEST_CASE("package manifest v3: extensions are a comma-separated list") {
    auto properties = minimal_v3_properties();
    properties["app.0.extensions"] = "lua,JSON";
    PackageManifest package {};
    AppManifestBinding bindings[1] {};
    REQUIRE_EQ(package_manifest_parse_v3(properties, package, bindings, 1), ERROR_NONE);
    CHECK_EQ(std::string(bindings[0].extensions), "lua,JSON");
}

TEST_CASE("package manifest v3: invalid extensions reject the manifest") {
    for (const char* value : { "", ",", "lua,", ".lua", "a.b", "a b", "abcdefghijklmnop" }) {
        CAPTURE(value);
        auto properties = minimal_v3_properties();
        properties["app.0.extensions"] = value;
        PackageManifest package {};
        CHECK_EQ(parse(properties, package), ERROR_INVALID_ARGUMENT);
    }
}

TEST_CASE("package manifest: a translated name is found for the locale, then for the language") {
    auto properties = minimal_v3_properties();
    properties["app.0.name.de-DE"] = "Uhr";
    properties["app.0.name.ja"] = "時計";
    std::string name;
    REQUIRE_EQ(package_manifest_find_localised_name(properties, "test.package.app", "de-DE", name), ERROR_NONE);
    CHECK_EQ(name, "Uhr");
    REQUIRE_EQ(package_manifest_find_localised_name(properties, "test.package.app", "ja-JP", name), ERROR_NONE);
    CHECK_EQ(name, "時計");
    CHECK_EQ(package_manifest_find_localised_name(properties, "test.package.app", "fr-FR", name), ERROR_NOT_FOUND);
    CHECK_EQ(package_manifest_find_localised_name(properties, "other.app", "de-DE", name), ERROR_NOT_FOUND);
}

TEST_CASE("package manifest: a translated name belongs to its own app") {
    auto properties = minimal_v3_properties();
    properties["app.1.id"] = "test.package.second";
    properties["app.1.name"] = "Second";
    properties["app.1.binary"] = "second";
    properties["app.1.name.de-DE"] = "Zweite";
    std::string name;
    CHECK_EQ(package_manifest_find_localised_name(properties, "test.package.app", "de-DE", name), ERROR_NOT_FOUND);
    REQUIRE_EQ(package_manifest_find_localised_name(properties, "test.package.second", "de-DE", name), ERROR_NONE);
    CHECK_EQ(name, "Zweite");
}

TEST_CASE("package manifest: translated names don't change how the manifest parses") {
    auto properties = minimal_v3_properties();
    properties["app.0.name.de-DE"] = "Uhr";
    properties["name.de-DE"] = "Uhr";
    PackageManifest package {};
    AppManifestBinding bindings[1] {};
    REQUIRE_EQ(package_manifest_parse_v3(properties, package, bindings, 1), ERROR_NONE);
    CHECK_EQ(package.app_manifest_count, 1);
    CHECK_EQ(std::string(bindings[0].manifest.name), "App");
}

TEST_CASE("package manifest: an invalid translated name is rejected") {
    auto properties = minimal_v3_properties();
    std::string name;
    for (const char* value : { "", "Tab\tName", "\xC3", "\xC0\xAF", "\xED\xA0\x80", "123456789012345678901234567890123" }) {
        CAPTURE(value);
        properties["app.0.name.de-DE"] = value;
        CHECK_EQ(package_manifest_find_localised_name(properties, "test.package.app", "de-DE", name), ERROR_INVALID_ARGUMENT);
    }
}

TEST_CASE("app manifest: translated names may have any printable character") {
    CHECK(app_manifest_localised_name_is_valid("Réveil"));
    CHECK(app_manifest_localised_name_is_valid("시계"));
    CHECK(app_manifest_localised_name_is_valid("Rechner (Pro)"));
    CHECK(app_manifest_localised_name_is_valid("😀"));
    // 11 characters of 3 bytes: 33 bytes
    CHECK_FALSE(app_manifest_localised_name_is_valid("時時時時時時時時時時時"));
}

TEST_CASE("package manifest: translated names are only read from V3 manifests") {
    auto properties = minimal_v3_properties();
    properties["manifest.version"] = "0.2";
    properties["app.0.name.de-DE"] = "Uhr";
    std::string name;
    CHECK_EQ(package_manifest_find_localised_name(properties, "test.package.app", "de-DE", name), ERROR_NOT_FOUND);
}
