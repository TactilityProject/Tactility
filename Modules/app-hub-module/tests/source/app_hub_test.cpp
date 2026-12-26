#include "doctest.h"

#include <app_hub/app_hub.h>
#include <app_hub/app_hub_catalog.h>
#include <app_hub/app_hub_service.h>

#include <app/manager.h>

#include <service/manager.h>
#include <service/paths.h>

#include <tactility/delay.h>
#include <tactility/paths.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

const char* TEST_ROOT = "/tmp/tactility_app_hub_test";

const char* CATALOG = R"({
  "page": 1, "pageCount": 1,
  "apps": [
    {
      "id": "beta.tool", "version": 1, "name": "beta tool",
      "description": "The beta tool"
    },
    {
      "id": "alpha.app", "version": 2, "name": "Alpha App",
      "description": "The alpha app"
    }
  ]
})";


std::string getUserDataPath(const std::string& fileName) {
    char path[FILE_MAX_PATH_STRING_LENGTH];
    REQUIRE_EQ(service_paths_get_user_data_path(APP_HUB_SERVICE_ID, fileName.c_str(), path, sizeof(path)), ERROR_NONE);
    return path;
}

void writeUserDataFile(const std::string& fileName, const char* contents) {
    FILE* file = fopen(getUserDataPath(fileName).c_str(), "w");
    REQUIRE_NE(file, nullptr);
    fputs(contents, file);
    fclose(file);
}

/** Stores a list as the catalog that was downloaded from a repository */
void writeCatalog(const char* repositoryUrl, const char* json) {
    writeUserDataFile("index.json", json);
    const auto catalogPath = getUserDataPath(app_hub_catalog_get_catalog_file(repositoryUrl));
    remove(catalogPath.c_str());
    int32_t pageCount = 0;
    REQUIRE(app_hub_catalog_append_page(getUserDataPath("index.json").c_str(), catalogPath.c_str(), pageCount));
}

/** All tests share one data directory and catalog */
void ensureFixture() {
    static bool created = false;
    if (created) {
        return;
    }
    created = true;

    std::filesystem::remove_all(TEST_ROOT);
    paths_set_root_path_override(TEST_ROOT);
    std::filesystem::create_directories(std::filesystem::path(getUserDataPath("index.json")).parent_path());
    writeCatalog(app_hub_catalog_get_official_url(), CATALOG);

    REQUIRE_EQ(service_manager_add(&app_hub_service_manifest, true), ERROR_NONE);
}

std::vector<AppHubApp> search(const char* query) {
    std::vector<AppHubApp> apps;
    REQUIRE_EQ(app_hub_search(query, [](const AppHubApp* app, void* context) {
        static_cast<std::vector<AppHubApp>*>(context)->push_back(*app);
        return true;
    }, &apps), ERROR_NONE);
    return apps;
}

/** Waits for the next event of the subscription */
AppHubEvent waitForEvent(AppHubEventSubscription& sub) {
    AppHubEvent event {};
    REQUIRE_EQ(app_hub_event_await(&sub, pdMS_TO_TICKS(5000)), ERROR_NONE);
    REQUIRE_EQ(app_hub_event_poll(&sub, &event), ERROR_NONE);
    return event;
}

} // namespace

TEST_CASE("app_hub_search lists catalog apps sorted by name") {
    ensureFixture();
    const auto apps = search(nullptr);
    REQUIRE_EQ(apps.size(), 2);
    CHECK_EQ(std::string(apps[0].id), "alpha.app");
    CHECK_EQ(std::string(apps[0].name), "Alpha App");
    CHECK_EQ(apps[0].version_code, 2);
    CHECK_EQ(std::string(apps[0].short_description), "The alpha app");
    CHECK(apps[0].in_catalog);
    CHECK_FALSE(apps[0].installed);
    CHECK_EQ(std::string(apps[1].id), "beta.tool");
}

TEST_CASE("app_hub_search filters by name and id ignoring case") {
    ensureFixture();
    auto apps = search("TOOL");
    REQUIRE_EQ(apps.size(), 1);
    CHECK_EQ(std::string(apps[0].id), "beta.tool");

    apps = search("alp");
    REQUIRE_EQ(apps.size(), 1);
    CHECK_EQ(std::string(apps[0].id), "alpha.app");

    CHECK(search("nothing matches").empty());
    CHECK_EQ(search("").size(), 2);
}

TEST_CASE("app_hub_get_details and app_hub_get_icon fail for apps that aren't in the catalog") {
    ensureFixture();
    char buffer[64];
    AppHubAppDetails details {};
    CHECK_EQ(app_hub_get_details("missing", buffer, sizeof(buffer), &details, nullptr), ERROR_NOT_FOUND);
    CHECK_EQ(app_hub_get_icon("missing", false, buffer, sizeof(buffer), nullptr), ERROR_NOT_FOUND);
}

TEST_CASE("app_hub merges installed packages with the catalog") {
    ensureFixture();
    PackageManifest alpha {};
    strcpy(alpha.id, "alpha.app");
    strcpy(alpha.version_name, "1.0");
    alpha.version_code = 1;
    PackageManifest sideloaded {};
    strcpy(sideloaded.id, "sideloaded");
    strcpy(sideloaded.version_name, "3.0");
    sideloaded.version_code = 3;
    REQUIRE_EQ(app_manager_add_package(&alpha, nullptr, 0), ERROR_NONE);
    REQUIRE_EQ(app_manager_add_package(&sideloaded, nullptr, 0), ERROR_NONE);

    AppHubApp app {};
    REQUIRE_EQ(app_hub_get_app("alpha.app", &app), ERROR_NONE);
    CHECK(app.installed);
    CHECK(app.in_catalog);
    CHECK(app.update_available);
    CHECK_EQ(std::string(app.installed_version_name), "1.0");

    REQUIRE_EQ(app_hub_get_app("sideloaded", &app), ERROR_NONE);
    CHECK(app.installed);
    CHECK_FALSE(app.in_catalog);
    CHECK_FALSE(app.update_available);
    CHECK_EQ(std::string(app.name), "sideloaded");

    CHECK_EQ(search(nullptr).size(), 3);
    CHECK_EQ(app_hub_get_app("other", &app), ERROR_NOT_FOUND);

    CHECK_EQ(app_manager_remove_package("alpha.app"), ERROR_NONE);
    CHECK_EQ(app_manager_remove_package("sideloaded"), ERROR_NONE);
}

TEST_CASE("app_hub operations report their outcome and the worker stops when idle") {
    ensureFixture();
    TaskEventGroup group {};
    task_event_group_construct(&group);
    AppHubEventSubscription sub {};
    REQUIRE_EQ(app_hub_event_subscribe(&sub, &group), ERROR_NONE);

    uint32_t removeId = 0;
    REQUIRE_EQ(app_hub_remove("missing", &removeId), ERROR_NONE);
    CHECK(app_hub_is_worker_running());
    AppHubEvent event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_REMOVING);
    CHECK_EQ(event.operation_id, removeId);
    CHECK_EQ(std::string(event.app_id), "missing");
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_REMOVED);
    CHECK_EQ(std::string(event.app_id), "missing");
    CHECK_EQ(event.operation_id, removeId);
    CHECK_EQ(event.result, ERROR_NOT_FOUND);

    uint32_t installId = 0;
    REQUIRE_EQ(app_hub_install("unknown", &installId), ERROR_NONE);
    CHECK_NE(installId, removeId);
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_INSTALLING);
    CHECK_EQ(std::string(event.app_id), "unknown");
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_INSTALLED);
    CHECK_EQ(std::string(event.app_id), "unknown");
    CHECK_EQ(event.operation_id, installId);
    CHECK_EQ(event.result, ERROR_NOT_FOUND);

    // The worker stops after the timeout in short_worker_idle_timeout.cpp
    for (int i = 0; i < 300 && app_hub_is_worker_running(); i++) {
        delay_millis(10);
    }
    CHECK_FALSE(app_hub_is_worker_running());

    // A new operation starts the worker again
    REQUIRE_EQ(app_hub_remove("missing", &removeId), ERROR_NONE);
    CHECK(app_hub_is_worker_running());
    CHECK_EQ(waitForEvent(sub).type, APP_HUB_EVENT_REMOVING);
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_REMOVED);
    CHECK_EQ(event.operation_id, removeId);

    CHECK_EQ(app_hub_event_await(&sub, pdMS_TO_TICKS(10)), ERROR_TIMEOUT);
    CHECK_EQ(app_hub_event_unsubscribe(&sub), ERROR_NONE);
    task_event_group_destruct(&group);
}

TEST_CASE("app_hub queues operations of different apps and runs them in order") {
    ensureFixture();
    TaskEventGroup group {};
    task_event_group_construct(&group);
    AppHubEventSubscription sub {};
    REQUIRE_EQ(app_hub_event_subscribe(&sub, &group), ERROR_NONE);

    uint32_t firstId = 0;
    uint32_t secondId = 0;
    REQUIRE_EQ(app_hub_remove("first", &firstId), ERROR_NONE);
    REQUIRE_EQ(app_hub_install("second", &secondId), ERROR_NONE);
    CHECK_NE(firstId, secondId);

    AppHubEvent event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_REMOVING);
    CHECK_EQ(event.operation_id, firstId);
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_REMOVED);
    CHECK_EQ(event.operation_id, firstId);
    CHECK_EQ(event.result, ERROR_NOT_FOUND);
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_INSTALLING);
    CHECK_EQ(event.operation_id, secondId);
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_INSTALLED);
    CHECK_EQ(event.operation_id, secondId);
    CHECK_EQ(event.result, ERROR_NOT_FOUND);

    CHECK_EQ(app_hub_event_unsubscribe(&sub), ERROR_NONE);
    task_event_group_destruct(&group);
}

TEST_CASE("app_hub drops newer events while a subscriber's queue is full") {
    ensureFixture();
    TaskEventGroup group {};
    task_event_group_construct(&group);
    AppHubEventSubscription polled {};
    AppHubEventSubscription unpolled {};
    REQUIRE_EQ(app_hub_event_subscribe(&polled, &group), ERROR_NONE);
    REQUIRE_EQ(app_hub_event_subscribe(&unpolled, &group), ERROR_NONE);

    // Each operation emits 2 events, so the last operation's events don't fit
    uint32_t ids[APP_HUB_EVENT_QUEUE_CAPACITY / 2 + 1] = {};
    for (auto& id : ids) {
        REQUIRE_EQ(app_hub_remove("missing", &id), ERROR_NONE);
        CHECK_EQ(waitForEvent(polled).type, APP_HUB_EVENT_REMOVING);
        CHECK_EQ(waitForEvent(polled).type, APP_HUB_EVENT_REMOVED);
    }

    std::vector<uint32_t> received;
    AppHubEvent event {};
    while (app_hub_event_poll(&unpolled, &event) == ERROR_NONE) {
        received.push_back(event.operation_id);
    }
    REQUIRE_EQ(received.size(), APP_HUB_EVENT_QUEUE_CAPACITY);
    CHECK_EQ(received.front(), ids[0]);
    CHECK_EQ(received.back(), ids[APP_HUB_EVENT_QUEUE_CAPACITY / 2 - 1]);

    CHECK_EQ(app_hub_event_unsubscribe(&unpolled), ERROR_NONE);
    CHECK_EQ(app_hub_event_unsubscribe(&polled), ERROR_NONE);
    task_event_group_destruct(&group);
}

TEST_CASE("app_hub_update_all finishes without installs when nothing has an update") {
    ensureFixture();
    TaskEventGroup group {};
    task_event_group_construct(&group);
    AppHubEventSubscription sub {};
    REQUIRE_EQ(app_hub_event_subscribe(&sub, &group), ERROR_NONE);

    uint32_t id = 0;
    REQUIRE_EQ(app_hub_update_all(&id), ERROR_NONE);
    AppHubEvent event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_UPDATING);
    CHECK_EQ(event.operation_id, id);
    CHECK_EQ(std::string(event.app_id), "");
    event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_UPDATED);
    CHECK_EQ(event.operation_id, id);
    CHECK_EQ(event.result, ERROR_NONE);

    CHECK_EQ(app_hub_event_unsubscribe(&sub), ERROR_NONE);
    task_event_group_destruct(&group);
}

TEST_CASE("app_hub rejects invalid ids") {
    ensureFixture();
    CHECK_EQ(app_hub_install("", nullptr), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(app_hub_remove("an-id-that-is-far-too-long-for-a-package", nullptr), ERROR_INVALID_ARGUMENT);
}

namespace {

// Nothing listens on this port, so a refresh fails right away
const char* FIRST_URL = "https://127.0.0.1:1/first";
const char* SECOND_URL = "https://127.0.0.1:1/second";

const char* FIRST_CATALOG = R"({"pageCount": 1, "apps": [
    {"id": "shared.app", "version": 1, "name": "Shared first", "description": ""},
    {"id": "first.app", "version": 1, "name": "First", "description": ""}
]})";

const char* SECOND_CATALOG = R"({"pageCount": 1, "apps": [
    {"id": "shared.app", "version": 9, "name": "Shared second", "description": ""},
    {"id": "second.app", "version": 1, "name": "Second", "description": ""}
]})";

std::vector<AppHubRepository> getRepositories() {
    std::vector<AppHubRepository> repositories;
    REQUIRE_EQ(app_hub_repository_for_each([](const AppHubRepository* repository, void* context) {
        static_cast<std::vector<AppHubRepository>*>(context)->push_back(*repository);
        return true;
    }, &repositories), ERROR_NONE);
    return repositories;
}

/** Runs a change of the repositories and waits for its refresh */
template <typename Change>
error_t changeAndRefresh(Change change) {
    TaskEventGroup group {};
    task_event_group_construct(&group);
    AppHubEventSubscription sub {};
    REQUIRE_EQ(app_hub_event_subscribe(&sub, &group), ERROR_NONE);
    REQUIRE_EQ(change(), ERROR_NONE);
    CHECK_EQ(waitForEvent(sub).type, APP_HUB_EVENT_REFRESHING);
    const AppHubEvent event = waitForEvent(sub);
    CHECK_EQ(event.type, APP_HUB_EVENT_REFRESHED);
    CHECK_EQ(app_hub_event_unsubscribe(&sub), ERROR_NONE);
    task_event_group_destruct(&group);
    return event.result;
}

} // namespace

TEST_CASE("app_hub keeps the apps of the repositories when they can't be refreshed") {
    ensureFixture();
    // The official repository is disabled, so this test doesn't use the internet
    writeUserDataFile("repositories.txt", "0\t\n");
    CHECK(search(nullptr).empty());

    // A file that is left of an earlier removal isn't used
    writeCatalog(FIRST_URL, FIRST_CATALOG);
    CHECK_NE(changeAndRefresh([] { return app_hub_repository_add(FIRST_URL); }), ERROR_NONE);
    CHECK(search(nullptr).empty());
    writeCatalog(FIRST_URL, FIRST_CATALOG);
    CHECK_EQ(search(nullptr).size(), 2);
    CHECK_NE(changeAndRefresh([] { return app_hub_repository_add(SECOND_URL); }), ERROR_NONE);
    writeCatalog(SECOND_URL, SECOND_CATALOG);

    // An app that is in both is from the first repository
    auto apps = search(nullptr);
    REQUIRE_EQ(apps.size(), 3);
    CHECK_EQ(std::string(apps[2].name), "Shared first");
    AppHubApp app {};
    REQUIRE_EQ(app_hub_get_app("shared.app", &app), ERROR_NONE);
    CHECK_EQ(app.version_code, 1);

    auto repositories = getRepositories();
    REQUIRE_EQ(repositories.size(), 3);
    CHECK_EQ(repositories[0].refresh_error, ERROR_NONE);
    CHECK_NE(repositories[1].refresh_error, ERROR_NONE);
    CHECK_NE(repositories[2].refresh_error, ERROR_NONE);

    CHECK_NE(changeAndRefresh([] { return app_hub_repository_set_enabled(FIRST_URL, false); }), ERROR_NONE);
    REQUIRE_EQ(app_hub_get_app("shared.app", &app), ERROR_NONE);
    CHECK_EQ(app.version_code, 9);
    CHECK_EQ(app_hub_get_app("first.app", &app), ERROR_NOT_FOUND);

    // A removal that can't be saved keeps the apps and the error
    const auto blockedPath = getUserDataPath("repositories.txt.tt_new");
    std::filesystem::create_directories(blockedPath + "/file");
    CHECK_EQ(app_hub_repository_remove(SECOND_URL), ERROR_RESOURCE);
    std::filesystem::remove_all(blockedPath);
    CHECK_EQ(search(nullptr).size(), 2);
    CHECK_NE(getRepositories()[2].refresh_error, ERROR_NONE);

    CHECK_EQ(changeAndRefresh([] { return app_hub_repository_remove(SECOND_URL); }), ERROR_NONE);
    CHECK(search(nullptr).empty());
    CHECK_FALSE(std::filesystem::exists(getUserDataPath(app_hub_catalog_get_catalog_file(SECOND_URL))));

    CHECK_EQ(changeAndRefresh([] { return app_hub_repository_remove(FIRST_URL); }), ERROR_NONE);
    remove(getUserDataPath("repositories.txt").c_str());
    CHECK_EQ(search(nullptr).size(), 2);
}
