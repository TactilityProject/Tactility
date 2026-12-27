// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/install.h>
#include <app/loader.h>
#include <app/manager.h>
#include <app/package_manifest.h>
#include <app/private/manager_internal.h>
#include <app/private/module_loader.h>
#include <app/private/resources.h>
#include <app/private/scheduler.h>
#include <app/resources.h>
#include <app/start.h>

#include <service/manager.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/module.h>
#include <tactility/paths.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

extern ServiceManifest loader_service_manifest; // app-posix-module's own

namespace {

std::atomic<int> g_starts { 0 };
std::atomic<int> g_stops { 0 };
// The app that tracked resources are attributed to while the module starts or stops
AppInstanceId g_owner_in_module = 0;
// Its next start fails, with a reference that keeps it loaded
Module* g_stuck_module = nullptr;
// The next module that starts becomes g_stuck_module
bool g_stick_next_module = false;
// An app to start while the module stops, and the result
const char* g_app_to_start = nullptr;
error_t g_app_start_result = ERROR_NONE;

const AppLoaderApi& path_loader() {
    if (service_manager_find_instance(APP_LOADER_PATH_SERVICE_ID) == nullptr) {
        service_manager_add(&loader_service_manifest, /*auto_start=*/true);
    }
    ServiceInstance* instance = service_manager_find_instance(APP_LOADER_PATH_SERVICE_ID);
    return *static_cast<const AppLoaderApi*>(service_instance_get_data(instance));
}

// Keeps the installed fixture loaded so its static Module stays valid. dlopen() yields the same instance for every load of one file.
Module* hold_fixture(AppRuntime* out_runtime) {
    const auto& loader = path_loader();
    AppLocation location { APP_LOCATION_PATH, const_cast<char*>(MODULE_INSTALL_DIR_BINARY_PATH) };
    REQUIRE_EQ(loader.load(location, out_runtime), ERROR_NONE);
    Module* module = nullptr;
    REQUIRE_EQ(loader.get_module(*out_runtime, &module), ERROR_NONE);
    return module;
}

} // namespace

// Called by the dlopen()ed module fixture
extern "C" bool module_fixture_event(Module* module, bool started) {
    (started ? g_starts : g_stops)++;
    g_owner_in_module = app_resources_current_app();
    if (started && g_stick_next_module) {
        g_stuck_module = module;
    }
    if (started && g_stuck_module != nullptr) {
        CHECK_EQ(module_get_code(g_stuck_module), ERROR_NONE);
        return false;
    }
    if (!started && g_app_to_start != nullptr) {
        AppStartContext context;
        CHECK_EQ(app_start_context_from_id(g_app_to_start, &context), ERROR_NONE);
        AppInstanceId instance_id = 0;
        g_app_start_result = app_start_with_context(&context, &instance_id);
    }
    return true;
}

TEST_CASE("loader get_module returns the module main() returned") {
    const auto& loader = path_loader();
    AppLocation location { APP_LOCATION_PATH, const_cast<char*>(MODULE_FIXTURE_PATH) };

    AppRuntime runtime = nullptr;
    REQUIRE_EQ(loader.load(location, &runtime), ERROR_NONE);

    Module* module = nullptr;
    REQUIRE_EQ(loader.get_module(runtime, &module), ERROR_NONE);
    REQUIRE_NE(module, nullptr);
    CHECK_EQ(std::string(module->name), "module-fixture");

    loader.unload(runtime);
}

TEST_CASE("module loader starts the modules of a package and stops them on unload") {
    path_loader();
    AppRuntime holder = nullptr;
    Module* module = hold_fixture(&holder);
    CHECK_FALSE(module_is_external(module));

    const int starts_before = g_starts;
    const int stops_before = g_stops;

    REQUIRE_EQ(app_module_loader_load_package("test.module.package", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_NONE);
    CHECK_EQ(g_starts - starts_before, 1);
    CHECK_EQ(g_stops - stops_before, 0);

    CHECK(module_is_external(module));

    CHECK_EQ(app_module_loader_load_package("test.module.package", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_INVALID_STATE);

    app_module_loader_unload_package("test.module.package");
    CHECK_EQ(g_stops - stops_before, 1);
    CHECK_FALSE(module_is_external(module));

    // Unloading again is a no-op
    app_module_loader_unload_package("test.module.package");
    CHECK_EQ(g_stops - stops_before, 1);

    path_loader().unload(holder);
}

TEST_CASE("module loader keeps a module that is in use loaded") {
    path_loader();
    AppRuntime holder = nullptr;
    Module* module = hold_fixture(&holder);

    const int stops_before = g_stops;
    REQUIRE_EQ(app_module_loader_load_package("test.module.busy", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_NONE);

    static Device device = { .name = "module_fixture_device", .config = nullptr, .parent = nullptr };
    REQUIRE_EQ(device_construct(&device), ERROR_NONE);
    REQUIRE_EQ(device_add(&device), ERROR_NONE);
    REQUIRE_EQ(driver_bind(module->drivers[0], &device), ERROR_NONE);

    // Refused, and nothing was stopped or unloaded
    CHECK_EQ(app_module_loader_unload_package("test.module.busy"), ERROR_RESOURCE_BUSY);
    CHECK_EQ(g_stops - stops_before, 0);
    CHECK(module_is_started(module));
    int listed = 0;
    app_module_for_each([](const AppModuleInfo*, void* context) { (*static_cast<int*>(context))++; }, &listed);
    CHECK_EQ(listed, 1);

    REQUIRE_EQ(driver_unbind(module->drivers[0], &device), ERROR_NONE);
    CHECK_EQ(app_module_loader_unload_package("test.module.busy"), ERROR_NONE);
    CHECK_EQ(g_stops - stops_before, 1);

    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    path_loader().unload(holder);
}

// app_ids of the copy is only valid during the visit
static AppPackage find_registered_package(const char* package_id) {
    struct Search {
        const char* package_id;
        AppPackage out;
        bool found;
    } search { package_id, {}, false };
    app_manager_for_each_package([](const AppPackage* package, void* context) {
        auto* search = static_cast<Search*>(context);
        if (strcmp(package->package.id, search->package_id) == 0) {
            search->out = *package;
            search->found = true;
        }
    }, &search);
    REQUIRE(search.found);
    return search.out;
}

static int count_failures(const char* package_id, const char* binary = "missing") {
    struct Search {
        const char* package_id;
        const char* binary;
        int count;
    } search { package_id, binary, 0 };
    app_module_for_each_failure([](const AppModuleFailure* failure, void* context) {
        auto* search = static_cast<Search*>(context);
        if (strcmp(failure->package_id, search->package_id) == 0) {
            CHECK_EQ(std::string(failure->binary), search->binary);
            CHECK_NE(failure->error, ERROR_NONE);
            search->count++;
        }
    }, &search);
    return search.count;
}

TEST_CASE("module loader leaves nothing running when a binary is missing") {
    path_loader();
    const int starts_before = g_starts;
    const int stops_before = g_stops;

    CHECK_NE(app_module_loader_load_package("test.module.partial", MODULE_INSTALL_DIR_PATH, { "module_fixture", "missing" }), ERROR_NONE);
    CHECK_EQ(g_starts - starts_before, 1);
    CHECK_EQ(g_stops - stops_before, 1);

    CHECK_EQ(count_failures("test.module.partial"), 1);

    // The failed attempt must not have left the package registered
    CHECK_EQ(app_module_loader_load_package("test.module.partial", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_NONE);
    CHECK_EQ(count_failures("test.module.partial"), 0);
    app_module_loader_unload_package("test.module.partial");
}

TEST_CASE("module loader keeps a module that doesn't start and that can't be unloaded") {
    path_loader();
    AppRuntime holder = nullptr;
    Module* module = hold_fixture(&holder);

    g_stuck_module = module;
    CHECK_EQ(app_module_loader_load_package("test.module.stuck", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_RESOURCE);
    g_stuck_module = nullptr;
    CHECK_EQ(count_failures("test.module.stuck", "module_fixture"), 1);
    CHECK_EQ(app_module_loader_unload_package("test.module.stuck"), ERROR_RESOURCE_BUSY);

    module_put_code(module);
    CHECK_EQ(app_module_loader_unload_package("test.module.stuck"), ERROR_NONE);
    CHECK_EQ(module->internal, nullptr);
    CHECK_EQ(count_failures("test.module.stuck"), 0);

    path_loader().unload(holder);
}

TEST_CASE("app_module_for_each visits the modules of loaded packages only") {
    path_loader();
    struct Visit {
        std::string package_id;
        std::string install_dir;
        Module* module = nullptr;
    };
    auto collect = [](const AppModuleInfo* info, void* context) {
        static_cast<std::vector<Visit>*>(context)->push_back({ info->package_id, info->install_dir, info->module });
    };

    std::vector<Visit> before;
    app_module_for_each(collect, &before);
    CHECK(before.empty());

    AppRuntime holder = nullptr;
    Module* module = hold_fixture(&holder);
    REQUIRE_EQ(app_module_loader_load_package("test.module.listed", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_NONE);

    std::vector<Visit> during;
    app_module_for_each(collect, &during);
    REQUIRE_EQ(during.size(), 1);
    CHECK_EQ(during[0].package_id, "test.module.listed");
    CHECK_EQ(during[0].install_dir, MODULE_INSTALL_DIR_PATH);
    CHECK_EQ(during[0].module, module);

    app_module_loader_unload_package("test.module.listed");
    std::vector<Visit> after;
    app_module_for_each(collect, &after);
    CHECK(after.empty());

    path_loader().unload(holder);
}

TEST_CASE("app_module_set_started starts and stops a loaded module by name") {
    path_loader();
    const int starts_before = g_starts;
    const int stops_before = g_stops;

    REQUIRE_EQ(app_module_loader_load_package("test.module.toggle", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_NONE);
    CHECK_EQ(g_starts - starts_before, 1);

    CHECK_EQ(app_module_set_started("test.module.toggle", "module-fixture", false), ERROR_NONE);
    CHECK_EQ(g_stops - stops_before, 1);
    // Stopping a stopped module does nothing
    CHECK_EQ(app_module_set_started("test.module.toggle", "module-fixture", false), ERROR_NONE);
    CHECK_EQ(g_stops - stops_before, 1);

    CHECK_EQ(app_module_set_started("test.module.toggle", "module-fixture", true), ERROR_NONE);
    CHECK_EQ(g_starts - starts_before, 2);
    CHECK_EQ(app_module_set_started("test.module.toggle", "module-fixture", true), ERROR_NONE);
    CHECK_EQ(g_starts - starts_before, 2);

    CHECK_EQ(app_module_set_started("test.module.toggle", "unknown", true), ERROR_NOT_FOUND);
    CHECK_EQ(app_module_set_started("unknown.package", "module-fixture", true), ERROR_NOT_FOUND);

    app_module_loader_unload_package("test.module.toggle");
    // Once unloaded, the module can't be reached anymore
    CHECK_EQ(app_module_set_started("test.module.toggle", "module-fixture", true), ERROR_NOT_FOUND);
}

TEST_CASE("a scanned package with a module that doesn't load can be uninstalled") {
    path_loader();
    char root[] = "/tmp/app_module_scan_test_XXXXXX";
    REQUIRE(mkdtemp(root) != nullptr);
    const std::string package_path = std::string(root) + "/test.module.broken";
    std::filesystem::create_directory(package_path);
    std::ofstream(package_path + "/manifest.properties")
        << "manifest.version=0.3\n"
           "id=test.module.broken\n"
           "version.name=1.0.0\n"
           "version.code=1\n"
           "target.sdk=" TT_VERSION "\n"
           "target.platforms=all\n"
           "module.0.binary=missing\n"
           "app.0.id=test.module.broken.app\n"
           "app.0.name=Broken\n"
           "app.0.binary=main\n";

    REQUIRE_EQ(app_manager_install_path_add(root), ERROR_NONE);
    app_manager_install_path_scan();

    CHECK(find_registered_package("test.module.broken").compatible);
    CHECK(find_registered_package("test.module.broken").modules_failed);
    CHECK_EQ(count_failures("test.module.broken"), 1);

    // The app needs the module
    AppStartContext context;
    REQUIRE_EQ(app_start_context_from_id("test.module.broken.app", &context), ERROR_NONE);
    AppInstanceId instance_id = 0;
    CHECK_EQ(app_start_with_context(&context, &instance_id), ERROR_NOT_SUPPORTED);

    CHECK_EQ(app_uninstall("test.module.broken"), ERROR_NONE);
    PackageSummary package;
    CHECK_EQ(app_manager_find_package("test.module.broken", &package), ERROR_NOT_FOUND);
    CHECK_EQ(count_failures("test.module.broken"), 0);
    CHECK_FALSE(std::filesystem::exists(package_path));
    std::filesystem::remove_all(root);
}

/** Writes a ustar archive with regular files */
static void write_tar(const std::string& path, const std::vector<std::pair<std::string, std::string>>& files) {
    std::ofstream archive(path, std::ios::binary);
    for (const auto& [name, content] : files) {
        char header[512] = {};
        strncpy(header, name.c_str(), 99);
        snprintf(header + 100, 8, "%07o", 0644);
        snprintf(header + 124, 12, "%011o", static_cast<unsigned>(content.size()));
        header[156] = '0';
        memcpy(header + 257, "ustar", 6);
        memcpy(header + 263, "00", 2);
        memset(header + 148, ' ', 8);
        unsigned checksum = 0;
        for (const char byte : header) {
            checksum += static_cast<unsigned char>(byte);
        }
        snprintf(header + 148, 8, "%06o", checksum);
        archive.write(header, sizeof(header));
        archive << content << std::string((512 - content.size() % 512) % 512, '\0');
    }
    archive << std::string(1024, '\0');
}

TEST_CASE("an installed package and its module") {
    path_loader();
    char root[] = "/tmp/app_module_install_test_XXXXXX";
    REQUIRE(mkdtemp(root) != nullptr);
    paths_set_root_path_override(root);
    std::ifstream fixture(MODULE_INSTALL_DIR_BINARY_PATH, std::ios::binary);
    const std::string binary((std::istreambuf_iterator<char>(fixture)), std::istreambuf_iterator<char>());
    const std::string package_path = std::string(root) + "/test.module.live.app";
    write_tar(package_path, {
        { "manifest.properties",
            "manifest.version=0.3\n"
            "id=test.module.live\n"
            "version.name=1.0.0\n"
            "version.code=1\n"
            "target.sdk=" TT_VERSION "\n"
            "target.platforms=all\n"
            "module.0.binary=module_fixture\n"
            "app.0.id=test.module.live.app\n"
            "app.0.name=Live\n"
            "app.0.binary=main\n" },
        { MODULE_INSTALL_DIR_BINARY_PATH + strlen(MODULE_INSTALL_DIR_PATH) + 1, binary },
    });

    SUBCASE("its apps don't start while it is removed") {
        REQUIRE_EQ(app_install(package_path.c_str()), ERROR_NONE);
        g_app_start_result = ERROR_NONE;
        g_app_to_start = "test.module.live.app";
        CHECK_EQ(app_uninstall("test.module.live"), ERROR_NONE);
        g_app_to_start = nullptr;
        CHECK_EQ(g_app_start_result, ERROR_RESOURCE_BUSY);
    }

    SUBCASE("its apps don't start when its module failed and can't be unloaded") {
        g_stick_next_module = true;
        CHECK_EQ(app_install(package_path.c_str()), ERROR_RESOURCE);
        g_stick_next_module = false;
        CHECK(find_registered_package("test.module.live").modules_failed);
        REQUIRE_NE(g_stuck_module, nullptr);
        module_put_code(g_stuck_module);
        g_stuck_module = nullptr;
        CHECK_EQ(app_uninstall("test.module.live"), ERROR_NONE);
    }
    paths_set_root_path_override(nullptr);
    std::filesystem::remove_all(root);
}

TEST_CASE("a scan doesn't remove the package that replaced a scanned one") {
    path_loader();
    char root[] = "/tmp/app_module_scan_test_XXXXXX";
    REQUIRE(mkdtemp(root) != nullptr);
    const std::string package_path = std::string(root) + "/test.module.replaced";
    std::filesystem::create_directory(package_path);
    std::ofstream(package_path + "/manifest.properties")
        << "manifest.version=0.3\n"
           "id=test.module.replaced\n"
           "version.name=1.0.0\n"
           "version.code=1\n"
           "target.sdk=" TT_VERSION "\n"
           "target.platforms=all\n"
           "module.0.binary=missing\n"
           "app.0.id=test.module.replaced.old\n"
           "app.0.name=Old\n"
           "app.0.binary=main\n";
    REQUIRE_EQ(app_manager_install_path_add(root), ERROR_NONE);
    app_manager_install_path_scan();
    PackageSummary package;
    REQUIRE_EQ(app_manager_find_package("test.module.replaced", &package), ERROR_NONE);

    std::string path;
    CHECK_EQ(app_manager_install_path_release("test.module.replaced", path), ERROR_NONE);
    CHECK_EQ(path, package_path);
    AppManifest manifest;
    CHECK_EQ(app_manager_find_manifest("test.module.replaced.old", &manifest), ERROR_NOT_FOUND);
    CHECK_EQ(app_manager_find_package("test.module.replaced", &package), ERROR_NOT_FOUND);
    CHECK_EQ(count_failures("test.module.replaced"), 0);
    CHECK(std::filesystem::exists(package_path));
    CHECK_EQ(app_manager_install_path_release("test.module.replaced", path), ERROR_NOT_FOUND);

    PackageManifest replacement {};
    strcpy(replacement.id, "test.module.replaced");
    REQUIRE_EQ(app_manager_add_package(&replacement, nullptr, 0), ERROR_NONE);
    std::filesystem::remove_all(root);
    app_manager_install_path_scan();
    CHECK_EQ(app_manager_find_package("test.module.replaced", &package), ERROR_NONE);
    app_manager_remove_package("test.module.replaced");
}

TEST_CASE("what a module acquires while an app starts or stops it isn't attributed to the app") {
    path_loader();
    constexpr AppInstanceId app_id = 987654;
    REQUIRE_EQ(app_resources_register(app_id, {}, true), ERROR_NONE);

    app_scheduler_set_current_app_id(app_id);
    CHECK_EQ(app_resources_current_app(), app_id);

    g_owner_in_module = app_id;
    REQUIRE_EQ(app_module_loader_load_package("test.module.owner", MODULE_INSTALL_DIR_PATH, { "module_fixture" }), ERROR_NONE);
    CHECK_EQ(g_owner_in_module, 0);

    g_owner_in_module = app_id;
    REQUIRE_EQ(app_module_set_started("test.module.owner", "module-fixture", false), ERROR_NONE);
    CHECK_EQ(g_owner_in_module, 0);

    g_owner_in_module = app_id;
    REQUIRE_EQ(app_module_set_started("test.module.owner", "module-fixture", true), ERROR_NONE);
    CHECK_EQ(g_owner_in_module, 0);

    g_owner_in_module = app_id;
    REQUIRE_EQ(app_module_loader_unload_package("test.module.owner"), ERROR_NONE);
    CHECK_EQ(g_owner_in_module, 0);

    CHECK_EQ(app_resources_current_app(), app_id);
    app_scheduler_set_current_app_id(0);
    app_resources_release(app_id);
}

TEST_CASE("a scan loads the modules of a package only when it is built for this SDK version") {
    path_loader();
    char root[] = "/tmp/app_module_scan_test_XXXXXX";
    REQUIRE(mkdtemp(root) != nullptr);
    REQUIRE_EQ(app_manager_install_path_add(root), ERROR_NONE);

    const auto add_package = [&](const std::string& id, const std::string& sdk_line) {
        const std::string package_path = std::string(root) + "/" + id;
        const std::string binary_path = package_path + (MODULE_INSTALL_DIR_BINARY_PATH + strlen(MODULE_INSTALL_DIR_PATH));
        std::filesystem::create_directories(std::filesystem::path(binary_path).parent_path());
        // std::filesystem::copy_file() fails with EINTR when the tick signal of FreeRTOS interrupts it, file streams retry
        std::ofstream binary(binary_path, std::ios::binary);
        binary << std::ifstream(MODULE_INSTALL_DIR_BINARY_PATH, std::ios::binary).rdbuf();
        binary.close();
        REQUIRE(binary.good());
        REQUIRE_EQ(std::filesystem::file_size(binary_path), std::filesystem::file_size(MODULE_INSTALL_DIR_BINARY_PATH));
        std::ofstream(package_path + "/manifest.properties")
            << "manifest.version=0.3\n"
               "id=" << id << "\n"
               "version.name=1.0.0\n"
               "version.code=1\n"
            << sdk_line <<
               "target.platforms=all\n"
               "module.0.binary=module_fixture\n"
               "app.0.id=" << id << ".app\n"
               "app.0.name=App\n"
               "app.0.binary=main\n";
    };
    add_package("test.module.sdk.older", "target.sdk=0.8.0\n");
    add_package("test.module.sdk.newer", "target.sdk=99.0.0\n");
    add_package("test.module.sdk.empty", "target.sdk=\n");

    const int starts_before = g_starts;
    app_manager_install_path_scan();
    CHECK_EQ(g_starts, starts_before);
    for (const char* id : { "test.module.sdk.older", "test.module.sdk.newer", "test.module.sdk.empty" }) {
        CAPTURE(id);
        PackageSummary package;
        CHECK_EQ(app_manager_find_package(id, &package), ERROR_NONE);
        CHECK(find_registered_package(id).modules_failed);
        AppStartContext context;
        REQUIRE_EQ(app_start_context_from_id((std::string(id) + ".app").c_str(), &context), ERROR_NONE);
        AppInstanceId instance_id = 0;
        CHECK_EQ(app_start_with_context(&context, &instance_id), ERROR_NOT_SUPPORTED);
        CHECK_EQ(app_uninstall(id), ERROR_NONE);
    }

    add_package("test.module.sdk.current", "target.sdk=" TT_VERSION "\n");
    app_manager_install_path_scan();
    CHECK_EQ(g_starts, starts_before + 1);
    CHECK_FALSE(find_registered_package("test.module.sdk.current").modules_failed);
    CHECK_EQ(app_uninstall("test.module.sdk.current"), ERROR_NONE);
    std::filesystem::remove_all(root);
}
