// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/install.h>
#include <app/loader.h>
#include <app/manager.h>
#include <app/start.h>

#include <service/manager.h>

#include <tactility/delay.h>
#include <tactility/paths.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

extern ServiceManifest app_internal_loader_service_manifest;

namespace {

std::atomic<bool> stubborn_app_can_end { false };

/** Ignores that it's asked to close */
int32_t stubborn_app_main(int, char*[]) {
    while (!stubborn_app_can_end) {
        delay_millis(5);
    }
    return 0;
}

/** Runs stubborn_app_main() as an app of the package that MANIFEST describes */
AppInstanceId start_stubborn_app() {
    if (service_manager_find_instance(APP_LOADER_MEMORY_SERVICE_ID) == nullptr) {
        service_manager_add(&app_internal_loader_service_manifest, /*auto_start=*/true);
    }
    stubborn_app_can_end = false;
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.platform.app", &context), ERROR_NONE);
    context.location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(stubborn_app_main) };
    AppInstanceId id = 0;
    REQUIRE_EQ(app_start_with_context(&context, &id), ERROR_NONE);
    return id;
}

void end_stubborn_app(AppInstanceId id) {
    stubborn_app_can_end = true;
    CHECK_EQ(app_manager_stop(id), ERROR_NONE);
}

/** A ustar archive with the files, in their order. A name that ends with '/' is a directory. */
std::string make_tar(const std::vector<std::pair<std::string, std::string>>& files) {
    std::string archive;
    for (const auto& [name, content] : files) {
        const bool directory = name.back() == '/';
        char header[512] = {};
        strncpy(header, name.c_str(), 99);
        snprintf(header + 100, 8, "%07o", directory ? 0755 : 0644);
        snprintf(header + 108, 8, "%07o", 0);
        snprintf(header + 116, 8, "%07o", 0);
        snprintf(header + 124, 12, "%011o", static_cast<unsigned>(content.size()));
        snprintf(header + 136, 12, "%011o", 0);
        header[156] = directory ? '5' : '0';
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

/** A scratch directory as the root path */
struct ScratchRoot {
    std::string path;

    ScratchRoot() {
        char pattern[] = "/tmp/app_install_test_XXXXXX";
        REQUIRE(mkdtemp(pattern) != nullptr);
        path = pattern;
        paths_set_root_path_override(path.c_str());
    }

    ~ScratchRoot() {
        paths_set_root_path_override(nullptr);
        std::filesystem::remove_all(path);
    }
};

constexpr auto* MANIFEST =
    "manifest.version=0.3\n"
    "id=test.platform\n"
    "version.name=1.0.0\n"
    "version.code=1\n"
    "target.sdk=0.8.0\n"
    "target.platforms=all\n"
    "app.0.id=test.platform.app\n"
    "app.0.name=App\n"
    "app.0.binary=main\n";

}

TEST_CASE("app_install counts the started installs") {
    const uint32_t before = app_install_get_started_count();
    CHECK_FALSE(app_install_is_active());
    CHECK_NE(app_install("/nonexistent/package.app"), ERROR_NONE);
    CHECK_FALSE(app_install_is_active());
    CHECK_EQ(app_install_get_started_count(), before + 1);
}

void write_package(const std::string& path, const std::string& archive) {
    FILE* file = fopen(path.c_str(), "wb");
    REQUIRE(file != nullptr);
    fwrite(archive.data(), 1, archive.size(), file);
    fclose(file);
}

TEST_CASE("app_install refuses packages that are incomplete, damaged or can't be read") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    const std::string archive = make_tar({ { "manifest.properties", MANIFEST }, { "file", "content" } });
    // A header and a block with the contents per file
    std::string damaged = archive;
    damaged[1024] ^= 1;
    for (const std::string& content : { archive.substr(0, 2048), archive.substr(0, 1024), archive.substr(0, 1100), damaged, std::string() }) {
        write_package(package_path, content);
        CHECK_NE(app_install(package_path.c_str()), ERROR_NONE);
    }
    // Opening a directory works, but reading it fails
    std::filesystem::remove(package_path);
    std::filesystem::create_directory(package_path);
    CHECK_NE(app_install(package_path.c_str()), ERROR_NONE);
    CHECK_FALSE(std::filesystem::exists(root.path + "/tactility/app/test.platform"));
    CHECK(std::filesystem::is_empty(root.path + "/tactility/app_install/staging"));
}

TEST_CASE("app_install skips entries of an unknown type") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    std::string archive = make_tar({ { "pax", "13 mtime=1.5\n" }, { "manifest.properties", MANIFEST } });
    // The type is part of the checksum
    archive[156] = 'x';
    snprintf(archive.data() + 148, 8, "%06o", static_cast<unsigned>(strtoul(archive.data() + 148, nullptr, 8)) + 'x' - '0');
    write_package(package_path, archive);
    CHECK_EQ(app_install(package_path.c_str()), ERROR_NONE);
    CHECK_FALSE(std::filesystem::exists(root.path + "/tactility/app/test.platform/pax"));
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
}

TEST_CASE("app_install refuses a package without binaries for this platform") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    write_package(package_path, make_tar({
        { "manifest.properties", MANIFEST },
        { "bin/other-platform/main.so", "binary" },
    }));

    CHECK_EQ(app_install(package_path.c_str()), ERROR_NOT_SUPPORTED);
    // The extracted package is removed again
    CHECK_FALSE(std::filesystem::exists(root.path + "/tactility/app_install/staging/test.platform.app"));
}

TEST_CASE("app_install refuses a package with an empty directory for this platform") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    write_package(package_path, make_tar({
        { "manifest.properties", MANIFEST },
        { "bin/" TACTILITY_POSIX_PLATFORM "/", "" },
        { "bin/other-platform/main.so", "binary" },
    }));

    CHECK_EQ(app_install(package_path.c_str()), ERROR_NOT_SUPPORTED);
    CHECK_FALSE(std::filesystem::exists(root.path + "/tactility/app_install/staging/test.platform.app"));
}

TEST_CASE("app_install refuses a package with modules for another SDK version and keeps the installed one") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    const std::string installed_path = root.path + "/tactility/app/test.platform";
    // Without modules, an app for another SDK version installs
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST } }));
    REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);

    std::string manifest_with_empty_sdk = MANIFEST;
    manifest_with_empty_sdk.replace(manifest_with_empty_sdk.find("target.sdk=0.8.0"), strlen("target.sdk=0.8.0"), "target.sdk=");
    for (const std::string& manifest : { std::string(MANIFEST), manifest_with_empty_sdk }) {
        write_package(package_path, make_tar({
            { "manifest.properties", manifest + "module.0.binary=driver\n" },
            { "bin/" TACTILITY_POSIX_PLATFORM "/driver.so", "binary" },
        }));
        CHECK_EQ(app_install(package_path.c_str()), ERROR_NOT_SUPPORTED);
        CHECK(std::filesystem::exists(installed_path + "/manifest.properties"));
        CHECK_FALSE(std::filesystem::exists(installed_path + "/bin"));
    }

    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
}

TEST_CASE("a package with an app that doesn't stop isn't updated or uninstalled") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    const std::string installed_path = root.path + "/tactility/app/test.platform";
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST }, { "old", "old" } }));
    AppManifest manifest {};

    SUBCASE("installed") {
        REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);
    }
    SUBCASE("found by a scan") {
        std::filesystem::create_directories(installed_path);
        write_package(installed_path + "/manifest.properties", MANIFEST);
        write_package(installed_path + "/old", "old");
        REQUIRE_EQ(app_manager_install_path_add((root.path + "/tactility/app").c_str()), ERROR_NONE);
        app_manager_install_path_scan();
    }
    REQUIRE_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NONE);

    const AppInstanceId id = start_stubborn_app();
    CHECK_EQ(app_uninstall("test.platform"), ERROR_RESOURCE_BUSY);
    CHECK_EQ(app_install(package_path.c_str()), ERROR_RESOURCE_BUSY);
    CHECK(std::filesystem::exists(installed_path + "/old"));
    CHECK_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NONE);

    // The package still works
    const AppInstanceId second_id = start_stubborn_app();
    end_stubborn_app(second_id);
    end_stubborn_app(id);
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
    CHECK_FALSE(std::filesystem::exists(installed_path));
    CHECK_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NOT_FOUND);
}

TEST_CASE("the path in a copy of a manifest stays valid after an update and an uninstall") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST } }));
    REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);
    AppManifest manifest {};
    REQUIRE_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NONE);
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.platform.app", &context), ERROR_NONE);
    const std::string path = static_cast<const char*>(manifest.location.location);

    REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);
    AppManifest updated {};
    REQUIRE_EQ(app_manager_find_manifest("test.platform.app", &updated), ERROR_NONE);
    CHECK_EQ(updated.location.location, manifest.location.location);

    REQUIRE_EQ(app_uninstall("test.platform"), ERROR_NONE);
    CHECK_EQ(path, static_cast<const char*>(manifest.location.location));
    CHECK_EQ(path, static_cast<const char*>(context.location.location));
}

TEST_CASE("app_install_package refuses a package with another id and keeps the installed one") {
    ScratchRoot root;
    const std::string package_path = root.path + "/download.app";
    const std::string installed_manifest = root.path + "/tactility/app/test.platform/manifest.properties";
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST } }));
    CHECK_EQ(app_install_package(package_path.c_str(), "test.other"), ERROR_INVALID_ARGUMENT);
    CHECK_FALSE(std::filesystem::exists(installed_manifest));
    CHECK_FALSE(std::filesystem::exists(root.path + "/tactility/app_install/staging/download.app"));

    REQUIRE_EQ(app_install_package(package_path.c_str(), "test.platform"), ERROR_NONE);
    CHECK_EQ(app_install_package(package_path.c_str(), "test.other"), ERROR_INVALID_ARGUMENT);
    CHECK(std::filesystem::exists(installed_manifest));
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
}

TEST_CASE("app_install refuses a package with the id of a built-in app and keeps the installed one") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    const std::string data_path = root.path + "/tactility";
    const std::string installed_path = data_path + "/app/test.platform";
    const AppManifest built_in { "test.builtin", "Built-in", APP_CATEGORY_USER, { APP_LOCATION_MEMORY, nullptr } };
    REQUIRE_EQ(app_manager_add(&built_in), ERROR_NONE);

    const std::string update = std::string(MANIFEST) +
        "app.1.id=test.builtin\n"
        "app.1.name=Other\n"
        "app.1.binary=other\n";
    write_package(package_path, make_tar({ { "manifest.properties", update } }));
    CHECK_EQ(app_install(package_path.c_str()), ERROR_ALREADY_EXISTS);
    CHECK_FALSE(std::filesystem::exists(installed_path));

    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST }, { "old", "old" } }));
    REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);
    write_package(package_path, make_tar({ { "manifest.properties", update } }));
    CHECK_EQ(app_install(package_path.c_str()), ERROR_ALREADY_EXISTS);
    CHECK(std::filesystem::exists(installed_path + "/old"));
    CHECK(std::filesystem::is_empty(data_path + "/app_install/backup"));
    CHECK(std::filesystem::is_empty(data_path + "/app_install/staging"));

    AppManifest manifest {};
    CHECK_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NONE);
    REQUIRE_EQ(app_manager_find_manifest("test.builtin", &manifest), ERROR_NONE);
    CHECK_EQ(manifest.location.type, APP_LOCATION_MEMORY);
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
    CHECK_EQ(app_manager_remove("test.builtin"), ERROR_NONE);
}

TEST_CASE("app_install keeps the installed package when the modules of its update don't load") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    const std::string data_path = root.path + "/tactility";
    const std::string installed_path = data_path + "/app/test.platform";
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST }, { "old", "old" } }));
    REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);

    std::string update = MANIFEST;
    update.replace(update.find("target.sdk=0.8.0"), strlen("target.sdk=0.8.0"), "target.sdk=" TT_VERSION);
    write_package(package_path, make_tar({
        { "manifest.properties", update + "module.0.binary=driver\n" },
        { "bin/" TACTILITY_POSIX_PLATFORM "/driver.so", "not a module" },
    }));
    CHECK_NE(app_install(package_path.c_str()), ERROR_NONE);

    CHECK(std::filesystem::exists(installed_path + "/old"));
    CHECK_FALSE(std::filesystem::exists(installed_path + "/bin"));
    AppManifest manifest {};
    CHECK_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NONE);
    CHECK(std::filesystem::is_empty(data_path + "/app_install/backup"));
    CHECK(std::filesystem::is_empty(data_path + "/app_install/staging"));

    // The restored package can be updated and uninstalled
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST }, { "new", "new" } }));
    CHECK_EQ(app_install(package_path.c_str()), ERROR_NONE);
    CHECK(std::filesystem::exists(installed_path + "/new"));
    CHECK_FALSE(std::filesystem::exists(installed_path + "/old"));
    CHECK(std::filesystem::is_empty(data_path + "/app_install/backup"));
    CHECK(std::filesystem::is_empty(data_path + "/app_install/staging"));
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
    CHECK_FALSE(std::filesystem::exists(installed_path));
}

TEST_CASE("a scan restores packages whose update was interrupted") {
    ScratchRoot root;
    const std::string app_path = root.path + "/tactility/app";
    const std::string work_path = root.path + "/tactility/app_install";
    for (const char* directory : { "/backup/test.moved", "/backup/test.replaced", "/staging/test.moved.app" }) {
        std::filesystem::create_directories(work_path + directory);
        write_package(work_path + directory + "/old", "old");
    }
    // Reset after the new version was moved into place, and before it was known to work
    std::filesystem::create_directories(app_path + "/test.replaced");
    write_package(app_path + "/test.replaced/new", "new");

    app_manager_install_path_scan();

    CHECK(std::filesystem::exists(app_path + "/test.moved/old"));
    CHECK(std::filesystem::exists(app_path + "/test.replaced/old"));
    CHECK_FALSE(std::filesystem::exists(app_path + "/test.replaced/new"));
    CHECK(std::filesystem::is_empty(work_path + "/backup"));
    CHECK(std::filesystem::is_empty(work_path + "/staging"));
}

TEST_CASE("app_install doesn't delete an installed package that has the name of the source file") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform";
    const std::string installed_manifest = root.path + "/tactility/app/test.platform/manifest.properties";
    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST } }));
    REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);

    write_package(package_path, "not a package");
    CHECK_NE(app_install(package_path.c_str()), ERROR_NONE);
    CHECK(std::filesystem::exists(installed_manifest));
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
}

TEST_CASE("app_install restores the backup of an earlier update that failed before it installs") {
    ScratchRoot root;
    const std::string package_path = root.path + "/test.platform.app";
    const std::string installed_path = root.path + "/tactility/app/test.platform";
    const std::string backup_path = root.path + "/tactility/app_install/backup/test.platform";
    std::filesystem::create_directories(installed_path);
    write_package(installed_path + "/incomplete", "incomplete");
    std::filesystem::create_directories(backup_path);
    write_package(backup_path + "/manifest.properties", MANIFEST);
    write_package(backup_path + "/old", "old");

    std::string update = MANIFEST;
    update.replace(update.find("target.sdk=0.8.0"), strlen("target.sdk=0.8.0"), "target.sdk=" TT_VERSION);
    write_package(package_path, make_tar({
        { "manifest.properties", update + "module.0.binary=driver\n" },
        { "bin/" TACTILITY_POSIX_PLATFORM "/driver.so", "not a module" },
    }));
    CHECK_NE(app_install(package_path.c_str()), ERROR_NONE);
    CHECK(std::filesystem::exists(installed_path + "/old"));
    CHECK_FALSE(std::filesystem::exists(installed_path + "/incomplete"));
    CHECK_FALSE(std::filesystem::exists(backup_path));
    AppManifest manifest {};
    CHECK_EQ(app_manager_find_manifest("test.platform.app", &manifest), ERROR_NONE);

    write_package(package_path, make_tar({ { "manifest.properties", MANIFEST }, { "new", "new" } }));
    CHECK_EQ(app_install(package_path.c_str()), ERROR_NONE);
    CHECK(std::filesystem::exists(installed_path + "/new"));
    CHECK_FALSE(std::filesystem::exists(installed_path + "/old"));
    CHECK_FALSE(std::filesystem::exists(backup_path));
    CHECK_EQ(app_uninstall("test.platform"), ERROR_NONE);
}
