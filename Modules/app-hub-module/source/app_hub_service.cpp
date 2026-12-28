// SPDX-License-Identifier: Apache-2.0
#include <app_hub/app_hub.h>
#include <app_hub/app_hub_catalog.h>
#include <app_hub/app_hub_service.h>

#include <app/install.h>
#include <app/manager.h>
#include <app/manifest.h>

#include <http/download.h>

#include <localisation/localisation.h>

#include <service/paths.h>

#include <tactility/OwnedMutex.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/filesystem/directory.h>
#include <tactility/filesystem/file.h>
#include <tactility/filesystem/fs.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/network.h>
#include <tactility/paths.h>
#include <tactility/time.h>

#include <tactility/std/deque.hpp>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <algorithm>
#include <atomic>
#include <new>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace {

constexpr auto* TAG = "app_hub";
// The catalog of firmware before 0.11.0, which had the apps of all repositories
constexpr auto* OLD_CATALOG_FILE_NAME = "index.txt";
constexpr auto* REPOSITORIES_FILE_NAME = "repositories.txt";
constexpr auto* CATALOG_TEMP_FILE_NAME = "catalog.tmp";
constexpr auto* CATALOG_DOWNLOAD_FILE_NAME = "index.json.tmp";
constexpr auto* ICONS_DIRECTORY_NAME = "icons";
// Guards against a list with an absurd page count
constexpr int CATALOG_MAX_PAGES = 100;
constexpr size_t WORKER_STACK_SIZE = 8192;

struct Operation {
    uint32_t id;
    AppHubOperationType type;
    PackageId app_id;
};

/** A repository of which the last refresh failed */
struct RefreshFailure {
    tt::std::string url;
    error_t error;
};

struct InstalledPackage {
    PackageSummary package;
    AppId first_app_id;
    bool sdk_compatible;
};

using AppList = tt::std::vector<AppHubApp>;

tt::OwnedMutex globalMutex;

void lock() { mutex_lock(&globalMutex.handle); }
void unlock() { mutex_unlock(&globalMutex.handle); }

// region State, guarded by the global lock

struct State {
    tt::std::deque<Operation> queue;
    Operation runningOperation {};
    bool operationRunning = false;
    uint32_t nextOperationId = 1;
    tt::std::vector<RefreshFailure> refreshFailures;
    /** The URLs of the repositories that the running refresh is done with */
    tt::std::vector<tt::std::string> refreshedUrls;
    AppHubEventSubscription* subscriptions = nullptr;

    bool serviceRunning = false;
    bool stopping = false;
    Thread* worker = nullptr;
    bool workerRunning = false;
    TaskEventGroup workerEvents {};
    uint32_t queueBit = 0;
    uint32_t stopBit = 0;
};

constexpr MemoryPolicy STATE_MEMORY_POLICY = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = alignof(State) };

/** Exists while the service does */
State* state = nullptr;

/** Locks, and unlocks again when the service doesn't exist */
bool lockState() {
    lock();
    if (state != nullptr) {
        return true;
    }
    unlock();
    return false;
}

// endregion

// region Events

AppHubEventType getStartedEventType(AppHubOperationType operation) {
    switch (operation) {
        case APP_HUB_OPERATION_REFRESH: return APP_HUB_EVENT_REFRESHING;
        case APP_HUB_OPERATION_INSTALL: return APP_HUB_EVENT_INSTALLING;
        case APP_HUB_OPERATION_REMOVE: return APP_HUB_EVENT_REMOVING;
        case APP_HUB_OPERATION_UPDATE_ALL: return APP_HUB_EVENT_UPDATING;
    }
    return APP_HUB_EVENT_REFRESHING;
}

AppHubEventType getFinishedEventType(AppHubOperationType operation) {
    switch (operation) {
        case APP_HUB_OPERATION_REFRESH: return APP_HUB_EVENT_REFRESHED;
        case APP_HUB_OPERATION_INSTALL: return APP_HUB_EVENT_INSTALLED;
        case APP_HUB_OPERATION_REMOVE: return APP_HUB_EVENT_REMOVED;
        case APP_HUB_OPERATION_UPDATE_ALL: return APP_HUB_EVENT_UPDATED;
    }
    return APP_HUB_EVENT_REFRESHED;
}

/**
 * Requires the global lock
 * @param[in] appId the app the event is about, which an update of all apps reports per app
 */
void emitEvent(AppHubEventType type, const Operation& operation, const char* appId, error_t result) {
    AppHubEvent event {};
    event.type = type;
    event.operation_id = operation.id;
    strcpy(event.app_id, appId);
    event.result = result;
    for (auto* sub = state->subscriptions; sub != nullptr; sub = sub->internal.next) {
        if (sub->internal.count >= APP_HUB_EVENT_QUEUE_CAPACITY) {
            LOG_W(TAG, "A subscriber's event queue is full: dropped an event of operation %lu", static_cast<unsigned long>(event.operation_id));
            continue;
        }
        const uint8_t tail = (sub->internal.head + sub->internal.count) % APP_HUB_EVENT_QUEUE_CAPACITY;
        sub->internal.queue[tail] = event;
        sub->internal.count++;
        task_event_group_signal(sub->internal.event_group, sub->bit);
    }
}

// endregion

// region Repositories

bool getUserDataPath(const char* fileName, char* path, size_t pathSize) {
    return service_paths_get_user_data_path(APP_HUB_SERVICE_ID, fileName, path, pathSize) == ERROR_NONE;
}

error_t ensureDirectory(const char* path) {
    const error_t error = directory_make(path, true);
    return (error == ERROR_ALREADY_EXISTS) ? ERROR_NONE : error;
}

struct Repository {
    tt::std::string url;
    bool enabled = true;
    bool official = false;
};

using RepositoryList = tt::std::vector<Repository>;

/** Where a catalog app is downloaded from */
struct Source {
    tt::std::string url;
    bool official = false;
};

const char* getCertificate(bool official) {
    return official ? app_hub_catalog_get_certificate() : "";
}

/**
 * Requires the global lock. The official repository is first, followed by the others in the order of the file.
 * A line of the file is "<1 or 0 for enabled>\t<url>", the official repository has an empty url.
 * @return false when the file can't be read, so it must not be replaced. The list then holds what could be read.
 */
bool loadRepositories(RepositoryList& repositories) {
    repositories.clear();
    repositories.push_back({ tt::std::string(app_hub_catalog_get_official_url()), true, true });
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (!getUserDataPath(REPOSITORIES_FILE_NAME, path, sizeof(path))) {
        return false;
    }
    const error_t recovered = file_replace_recover(path);
    if (recovered != ERROR_NONE) {
        return recovered == ERROR_NOT_FOUND;
    }
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        return false;
    }
    char line[APP_HUB_REPOSITORY_URL_MAX_LENGTH + 8];
    while (fgets(line, sizeof(line), file) != nullptr) {
        line[strcspn(line, "\r\n")] = '\0';
        if ((line[0] != '0' && line[0] != '1') || line[1] != '\t') {
            continue;
        }
        const bool enabled = line[0] == '1';
        const char* url = line + 2;
        if (url[0] == '\0') {
            repositories[0].enabled = enabled;
        } else if (repositories.size() < APP_HUB_REPOSITORY_MAX_COUNT) {
            repositories.push_back({ tt::std::string(url), enabled, false });
        }
    }
    const bool complete = ferror(file) == 0;
    fclose(file);
    return complete;
}

/** Requires the global lock */
bool saveRepositories(const RepositoryList& repositories) {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (service_paths_get_user_data_directory(APP_HUB_SERVICE_ID, directory, sizeof(directory)) != ERROR_NONE ||
        !getUserDataPath(REPOSITORIES_FILE_NAME, path, sizeof(path)) ||
        ensureDirectory(directory) != ERROR_NONE) {
        return false;
    }
    tt::std::string content;
    for (const auto& repository : repositories) {
        content += repository.enabled ? "1\t" : "0\t";
        content += repository.official ? "" : repository.url.c_str();
        content += '\n';
    }
    return file_write_binary(path, content.data(), content.size()) == ERROR_NONE;
}

// endregion

// region Catalog

/** @param[out] path the path of the catalog file of a repository, which doesn't have to exist */
bool getCatalogPath(const Repository& repository, char* path, size_t pathSize) {
    return getUserDataPath(app_hub_catalog_get_catalog_file(repository.url.c_str()).c_str(), path, pathSize);
}

/**
 * Requires the global lock
 * @param[out] path the path of the catalog file of a repository
 * @return false when the repository is disabled, or when its list was never downloaded
 */
bool getCatalogFile(const Repository& repository, char* path, size_t pathSize) {
    return repository.enabled && getCatalogPath(repository, path, pathSize) && file_replace_recover(path) == ERROR_NONE;
}

/**
 * Requires the global lock
 * @param[out] source the repository that has the entry
 */
bool findCatalogEntry(const char* id, AppHubCatalogEntry& entry, Source& source) {
    RepositoryList repositories;
    loadRepositories(repositories);
    char path[FILE_MAX_PATH_STRING_LENGTH];
    for (const auto& repository : repositories) {
        if (getCatalogFile(repository, path, sizeof(path)) && app_hub_catalog_find(path, id, entry)) {
            source = { repository.url, repository.official };
            return true;
        }
    }
    return false;
}

/** Requires the global lock */
error_t getRefreshError(const Repository& repository) {
    for (const auto& failure : state->refreshFailures) {
        if (failure.url == repository.url) {
            return failure.error;
        }
    }
    return ERROR_NONE;
}

/** Requires the global lock */
void setRefreshError(const Repository& repository, error_t error) {
    std::erase_if(state->refreshFailures, [&repository](const RefreshFailure& failure) { return failure.url == repository.url; });
    if (error != ERROR_NONE) {
        state->refreshFailures.push_back({ repository.url, error });
    }
}

// endregion

// region Apps

void copyString(char* target, size_t targetSize, const char* source) {
    strncpy(target, source, targetSize - 1);
    target[targetSize - 1] = '\0';
}

/** Copies the installed packages, as app_manager_for_each_package() holds the app manager's lock */
tt::std::vector<InstalledPackage> getInstalledPackages() {
    tt::std::vector<InstalledPackage> packages;
    app_manager_for_each_package([](const AppPackage* package, void* context) {
        auto& packages = *static_cast<tt::std::vector<InstalledPackage>*>(context);
        InstalledPackage installed {};
        installed.package = package->package;
        installed.sdk_compatible = package->sdk_compatible;
        if (package->app_id_count > 0) {
            copyString(installed.first_app_id, sizeof(installed.first_app_id), package->app_ids[0]);
        }
        packages.push_back(installed);
    }, &packages);
    return packages;
}

/**
 * Requires the global lock. Only one refresh can be queued or running at a time.
 * Installs and removes of different apps can be queued together, but an update of all apps excludes them.
 * @return the refresh, or the first install, remove or update of all apps
 */
const Operation* findPendingOperationOfKind(bool refresh) {
    if (state->operationRunning && (state->runningOperation.type == APP_HUB_OPERATION_REFRESH) == refresh) {
        return &state->runningOperation;
    }
    for (const auto& operation : state->queue) {
        if ((operation.type == APP_HUB_OPERATION_REFRESH) == refresh) {
            return &operation;
        }
    }
    return nullptr;
}

/** Requires the global lock */
const Operation* findPendingOperation(const char* id) {
    if (state->operationRunning && state->runningOperation.type != APP_HUB_OPERATION_REFRESH && strcmp(state->runningOperation.app_id, id) == 0) {
        return &state->runningOperation;
    }
    for (const auto& operation : state->queue) {
        if (operation.type != APP_HUB_OPERATION_REFRESH && strcmp(operation.app_id, id) == 0) {
            return &operation;
        }
    }
    return nullptr;
}

struct CollectContext {
    AppList& apps;
    const char* onlyId;
    /** The number of apps that are from earlier repositories */
    size_t earlierCount;
};

/**
 * Requires the global lock
 * @param onlyId the id of the only app to collect, or null for all apps
 */
AppList collectApps(const tt::std::vector<InstalledPackage>& installedPackages, const char* onlyId = nullptr) {
    AppList apps;
    RepositoryList repositories;
    loadRepositories(repositories);
    char catalogPath[FILE_MAX_PATH_STRING_LENGTH];
    for (const auto& repository : repositories) {
        if (!getCatalogFile(repository, catalogPath, sizeof(catalogPath))) {
            continue;
        }
        CollectContext collectContext { apps, onlyId, apps.size() };
        app_hub_catalog_for_each(catalogPath, [](const AppHubCatalogEntry& entry, void* context) {
            auto* collect = static_cast<CollectContext*>(context);
            if (collect->onlyId != nullptr && entry.id != collect->onlyId) {
                return true;
            }
            for (size_t i = 0; i < collect->earlierCount; i++) {
                if (entry.id == collect->apps[i].id) {
                    return true;
                }
            }
            AppHubApp app {};
            copyString(app.id, sizeof(app.id), entry.id.c_str());
            copyString(app.name, sizeof(app.name), entry.name.c_str());
            copyString(app.short_description, sizeof(app.short_description), entry.short_description.c_str());
            app.version_code = static_cast<uint64_t>(entry.version_code);
            app.has_icon = entry.has_icon;
            app.in_catalog = true;
            collect->apps.push_back(app);
            return collect->onlyId == nullptr;
        }, &collectContext);
    }

    for (const auto& installed : installedPackages) {
        if (onlyId != nullptr && strcmp(installed.package.id, onlyId) != 0) {
            continue;
        }
        auto existing = std::ranges::find_if(apps, [&installed](const AppHubApp& app) {
            return strcmp(app.id, installed.package.id) == 0;
        });
        AppHubApp* app;
        if (existing != apps.end()) {
            app = &*existing;
        } else {
            app = &apps.emplace_back();
            copyString(app->id, sizeof(app->id), installed.package.id);
            AppManifest manifest;
            const bool hasName = installed.first_app_id[0] != '\0' && app_manager_find_manifest(installed.first_app_id, &manifest) == ERROR_NONE;
            copyString(app->name, sizeof(app->name), hasName ? manifest.name : installed.package.id);
        }
        app->installed = true;
        copyString(app->installed_version_name, sizeof(app->installed_version_name), installed.package.version_name);
        app->installed_version_code = installed.package.version_code;
        // The catalog only has builds for the major version of this firmware (ADR 0023). After a switch of
        // channel, its build replaces one for another SDK version, even when that has a higher version code.
        app->update_available = app->in_catalog && (app->installed_version_code < app->version_code || !installed.sdk_compatible);
    }

    const Operation* pendingAppOperation = findPendingOperationOfKind(false);
    const bool updatingAll = pendingAppOperation != nullptr && pendingAppOperation->type == APP_HUB_OPERATION_UPDATE_ALL;
    for (auto& app : apps) {
        const Operation* pending = findPendingOperation(app.id);
        if (pending == nullptr && updatingAll && app.update_available) {
            pending = pendingAppOperation;
        }
        app.operation_pending = pending != nullptr;
        if (pending != nullptr) {
            app.pending_operation = pending->type;
        }
    }
    return apps;
}

bool containsIgnoringCase(const char* text, const char* part) {
    const std::string_view textView(text);
    const std::string_view partView(part);
    return std::ranges::search(textView, partView, [](char left, char right) {
        return std::tolower(static_cast<unsigned char>(left)) == std::tolower(static_cast<unsigned char>(right));
    }).begin() != textView.end() || partView.empty();
}

bool lessIgnoringCase(const AppHubApp& left, const AppHubApp& right) {
    return std::ranges::lexicographical_compare(std::string_view(left.name), std::string_view(right.name), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) < std::tolower(static_cast<unsigned char>(b));
    });
}

// endregion

// region Operations

/**
 * @param[in] certificate the PEM text that verifies the server, or an empty string for the trusted roots of the platform
 * @param[in] events the event group to wait on
 * @param[in] stopBits the bits of @a events that cancel the download, or 0. They stay signalled.
 */
error_t download(const char* url, const char* certificate, const char* targetPath, TaskEventGroup* events, uint32_t stopBits) {
    HttpDownloadSubscription sub {};
    if (http_download_subscribe(&sub, events) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }
    HttpClientConfig config;
    http_client_config_init(&config);
    config.certificate_pem = certificate[0] != '\0' ? certificate : nullptr;
    config.tls_version = HTTP_TLS_VERSION_1_3;
    if (http_download_start_with_config(url, targetPath, &config, &sub) != ERROR_NONE) {
        http_download_unsubscribe(&sub);
        return ERROR_RESOURCE;
    }

    while (true) {
        uint32_t flags = 0;
        task_event_group_wait(events, sub.bit | stopBits, false, &flags, portMAX_DELAY);
        if (flags & stopBits) {
            http_download_cancel(&sub);
            http_download_unsubscribe(&sub);
            // The wait cleared them, but the caller's own event loop handles them too
            task_event_group_signal(events, flags & stopBits);
            return ERROR_INVALID_STATE;
        }
        HttpDownloadEvent event {};
        if (http_download_poll(&sub, &event) == ERROR_NONE) {
            http_download_unsubscribe(&sub);
            if (event.type != HTTP_DOWNLOAD_EVENT_SUCCESS) {
                LOG_E(TAG, "Download of %s failed (status %d)", url, event.status_code);
                return ERROR_RESOURCE;
            }
            return ERROR_NONE;
        }
    }
}

/** Calls download(events, stopBits) with the event group of @a interrupt, or with a temporary one when it's NULL */
template <typename Download>
error_t downloadInterruptible(const AppHubInterrupt* interrupt, Download download) {
    if (interrupt != nullptr) {
        return download(interrupt->event_group, interrupt->bits);
    }
    TaskEventGroup events {};
    task_event_group_construct(&events);
    const error_t error = download(&events, 0);
    task_event_group_destruct(&events);
    return error;
}

// region Changing repositories

/** @return false when the text is not an HTTPS URL that can be stored */
bool normalizeUrl(const char* input, tt::std::string& url) {
    std::string_view text(input);
    while (!text.empty() && (text.front() == ' ' || text.back() == ' ' || text.back() == '/')) {
        if (text.front() == ' ') {
            text.remove_prefix(1);
        } else {
            text.remove_suffix(1);
        }
    }
    constexpr std::string_view SCHEME = "https://";
    if (text.size() <= SCHEME.size() || text.size() > APP_HUB_REPOSITORY_URL_MAX_LENGTH || !text.starts_with(SCHEME)) {
        return false;
    }
    for (const char character : text) {
        if (static_cast<unsigned char>(character) <= ' ' || character == 0x7f) {
            return false;
        }
    }
    url = tt::std::string(std::string(text).c_str());
    return true;
}

/**
 * Applies a change to the list, saves it and queues a refresh.
 * @param[in] change changes the list and sets its second parameter when there is something to save
 * @param[in] onSaved called with the global lock held, after the changed list was saved
 */
template <typename Change, typename OnSaved>
error_t changeRepositories(Change change, OnSaved onSaved) {
    if (!lockState()) {
        return ERROR_INVALID_STATE;
    }
    RepositoryList repositories;
    if (!loadRepositories(repositories)) {
        unlock();
        return ERROR_RESOURCE;
    }
    bool changed = false;
    error_t error = change(repositories, changed);
    if (error == ERROR_NONE && changed) {
        if (saveRepositories(repositories)) {
            onSaved();
        } else {
            error = ERROR_RESOURCE;
        }
    }
    unlock();
    if (error == ERROR_NONE && changed) {
        app_hub_refresh(nullptr);
    }
    return error;
}

Repository* findRepository(RepositoryList& repositories, const char* url) {
    tt::std::string normalized;
    if (!normalizeUrl(url, normalized)) {
        return nullptr;
    }
    for (auto& repository : repositories) {
        if (repository.url == normalized) {
            return &repository;
        }
    }
    return nullptr;
}

// endregion

/** Downloads the list of a repository and appends its apps to a catalog file */
error_t downloadList(const Repository& repository, const char* downloadPath, const char* catalogPath) {
    // The untranslated list says which translated lists there are: the one of the device's language replaces it
    std::string listLocale;
    bool checkLocales = true;
    char deviceLocale[16];
    if (localisation_get_locale(deviceLocale, sizeof(deviceLocale)) != ERROR_NONE) {
        deviceLocale[0] = '\0';
    }
    int32_t pageCount = 1;
    for (int32_t page = 1; page <= pageCount; page++) {
        const std::string url = app_hub_catalog_get_page_url(repository.url.c_str(), page, listLocale);
        const error_t error = download(url.c_str(), getCertificate(repository.official), downloadPath, &state->workerEvents, state->stopBit);
        if (error != ERROR_NONE) {
            // A translated list that fails before any of its apps were added falls back to the untranslated list
            if (error == ERROR_RESOURCE && page == 1 && !listLocale.empty()) {
                LOG_W(TAG, "Falling back to the untranslated list of %s", repository.url.c_str());
                listLocale.clear();
                page = 0;
                continue;
            }
            return error;
        }
        if (checkLocales) {
            checkLocales = false;
            std::vector<std::string> locales;
            if (!app_hub_catalog_read_locales(downloadPath, locales)) {
                file_remove(downloadPath);
                return ERROR_INVALID_ARGUMENT;
            }
            listLocale = app_hub_catalog_pick_locale(locales, deviceLocale);
            if (!listLocale.empty()) {
                file_remove(downloadPath);
                page = 0;
                continue;
            }
        }
        const bool appended = app_hub_catalog_append_page(downloadPath, catalogPath, pageCount);
        file_remove(downloadPath);
        if (!appended || pageCount > CATALOG_MAX_PAGES) {
            return ERROR_INVALID_ARGUMENT;
        }
    }
    return ERROR_NONE;
}

/**
 * Requires the global lock
 * @retval ERROR_NONE when @a next is the next repository to refresh
 * @retval ERROR_NOT_FOUND when there are no more repositories to refresh
 * @retval ERROR_RESOURCE when there can be more repositories, but the list can't be read
 */
error_t findNextRepository(Repository& next) {
    RepositoryList repositories;
    const bool complete = loadRepositories(repositories);
    for (const auto& repository : repositories) {
        if (repository.enabled && std::ranges::find(state->refreshedUrls, repository.url) == state->refreshedUrls.end()) {
            next = repository;
            return ERROR_NONE;
        }
    }
    return complete ? ERROR_NOT_FOUND : ERROR_RESOURCE;
}

/** Requires the global lock. Replaces the catalog file of a repository, unless the repository was removed. */
error_t storeCatalog(const Repository& repository, const char* tempCatalogPath) {
    RepositoryList repositories;
    const bool complete = loadRepositories(repositories);
    char catalogPath[FILE_MAX_PATH_STRING_LENGTH];
    if (findRepository(repositories, repository.url.c_str()) == nullptr) {
        return complete ? ERROR_NONE : ERROR_RESOURCE;
    }
    if (!getCatalogPath(repository, catalogPath, sizeof(catalogPath))) {
        return ERROR_NOT_FOUND;
    }
    return file_replace(tempCatalogPath, catalogPath);
}

/** Marks all enabled repositories as failed. @return the error */
error_t failRefresh(error_t error) {
    lock();
    RepositoryList repositories;
    loadRepositories(repositories);
    for (const auto& repository : repositories) {
        if (repository.enabled) {
            setRefreshError(repository, error);
        }
    }
    unlock();
    return error;
}

/** Removes the cached icons of app versions that aren't in the catalog of any repository */
void removeUnusedIcons() {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    if (!getUserDataPath(ICONS_DIRECTORY_NAME, directory, sizeof(directory))) {
        return;
    }
    tt::std::vector<tt::std::string> files;
    file_replace_recover_directory(directory);
    directory_list(directory, &files, [](const DirectoryEntry* entry, void* context) {
        // Other files can be downloads that are still running
        if (!entry->is_directory && std::string_view(entry->name).ends_with(".svg")) {
            static_cast<tt::std::vector<tt::std::string>*>(context)->push_back(entry->name);
        }
    });
    if (files.empty()) {
        return;
    }

    lock();
    RepositoryList repositories;
    bool complete = loadRepositories(repositories);
    for (const auto& repository : repositories) {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        const error_t error = getCatalogPath(repository, path, sizeof(path)) ? file_replace_recover(path) : ERROR_RESOURCE;
        // A repository without a catalog file was never downloaded
        if (error != ERROR_NOT_FOUND && (error != ERROR_NONE || !app_hub_catalog_exclude_icon_files(path, files))) {
            complete = false;
        }
    }
    unlock();
    if (!complete) {
        return;
    }
    for (const auto& file : files) {
        file_replace_remove((tt::std::string(directory) + "/" + file).c_str());
    }
}

/** @return the error of the last repository that failed. A repository that fails keeps its previous catalog file. */
error_t executeRefresh() {
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    char downloadPath[FILE_MAX_PATH_STRING_LENGTH];
    char tempCatalogPath[FILE_MAX_PATH_STRING_LENGTH];
    char oldCatalogPath[FILE_MAX_PATH_STRING_LENGTH];
    if (service_paths_get_user_data_directory(APP_HUB_SERVICE_ID, directory, sizeof(directory)) != ERROR_NONE ||
        !getUserDataPath(CATALOG_DOWNLOAD_FILE_NAME, downloadPath, sizeof(downloadPath)) ||
        !getUserDataPath(CATALOG_TEMP_FILE_NAME, tempCatalogPath, sizeof(tempCatalogPath)) ||
        !getUserDataPath(OLD_CATALOG_FILE_NAME, oldCatalogPath, sizeof(oldCatalogPath))) {
        return failRefresh(ERROR_NOT_FOUND);
    }
    const error_t directoryError = ensureDirectory(directory);
    if (directoryError != ERROR_NONE) {
        return failRefresh(directoryError);
    }
    file_remove(oldCatalogPath);

    lock();
    state->refreshedUrls.clear();
    unlock();
    error_t lastError = ERROR_NONE;
    while (true) {
        // The list is read again for every repository, as it can change during the refresh
        Repository repository;
        lock();
        const bool stop = state->stopping;
        const error_t found = stop ? ERROR_INVALID_STATE : findNextRepository(repository);
        unlock();
        if (stop) {
            return ERROR_INVALID_STATE;
        }
        if (found != ERROR_NONE) {
            if (found != ERROR_NOT_FOUND) {
                return found;
            }
            removeUnusedIcons();
            return lastError;
        }

        file_remove(tempCatalogPath);
        error_t error = downloadList(repository, downloadPath, tempCatalogPath);
        lock();
        if (error == ERROR_NONE) {
            error = storeCatalog(repository, tempCatalogPath);
        }
        const bool stopped = state->stopping;
        if (!stopped) {
            setRefreshError(repository, error);
        }
        state->refreshedUrls.push_back(repository.url);
        unlock();
        file_remove(downloadPath);
        file_remove(tempCatalogPath);
        if (error != ERROR_NONE && !stopped) {
            LOG_E(TAG, "Failed to refresh %s: %s", repository.url.c_str(), error_to_string(error));
            lastError = error;
        }
    }
}

/** Downloads and reads the details file of an app from its repository, see download() for the event group */
error_t fetchDetails(const char* id, const Source& source, AppHubCatalogDetails& details, TaskEventGroup* events, uint32_t stopBits) {
    char tempDirectory[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = paths_get_temp_path(tempDirectory, sizeof(tempDirectory));
    if (error != ERROR_NONE) {
        return error;
    }
    error = ensureDirectory(tempDirectory);
    if (error != ERROR_NONE) {
        return error;
    }
    // Every request has its own file, as several can be running for the same app: the install and the details screen
    static std::atomic<uint32_t> nextRequest { 0 };
    const std::string fileName = app_hub_catalog_get_details_file(id);
    const std::string path = std::string(tempDirectory) + "/" + std::to_string(nextRequest++) + "-" + fileName;
    error = download(app_hub_catalog_get_download_url(source.url.c_str(), fileName).c_str(), getCertificate(source.official), path.c_str(), events, stopBits);
    char locale[16];
    if (localisation_get_locale(locale, sizeof(locale)) != ERROR_NONE) {
        locale[0] = '\0';
    }
    if (error == ERROR_NONE && !app_hub_catalog_read_details(path.c_str(), details, locale)) {
        error = ERROR_INVALID_ARGUMENT;
    }
    if (path_exists(path.c_str())) {
        file_remove(path.c_str());
    }
    return error;
}

error_t executeInstall(const char* id) {
    AppHubCatalogEntry entry;
    Source source;
    lock();
    const bool found = findCatalogEntry(id, entry, source);
    unlock();
    if (!found) {
        return ERROR_NOT_FOUND;
    }
    AppHubCatalogDetails details;
    error_t detailsError = fetchDetails(id, source, details, &state->workerEvents, state->stopBit);
    if (detailsError != ERROR_NONE) {
        return detailsError;
    }
    const std::string& file = details.file;
    if (!app_hub_catalog_is_compatible(details)) {
        return ERROR_NOT_SUPPORTED;
    }

    char tempDirectory[FILE_MAX_PATH_STRING_LENGTH];
    error_t error = paths_get_temp_path(tempDirectory, sizeof(tempDirectory));
    if (error != ERROR_NONE) {
        return error;
    }
    error = ensureDirectory(tempDirectory);
    if (error != ERROR_NONE) {
        return error;
    }
    const auto separator = file.find_last_of('/');
    const tt::std::string fileName = (separator == std::string::npos) ? tt::std::string(file.c_str()) : tt::std::string(file.c_str() + separator + 1);
    const tt::std::string tempPath = tt::std::string(tempDirectory) + "/" + fileName;

    error = download(app_hub_catalog_get_download_url(source.url.c_str(), file).c_str(), getCertificate(source.official), tempPath.c_str(), &state->workerEvents, state->stopBit);
    if (error == ERROR_NONE) {
        error = app_install_package(tempPath.c_str(), id);
        if (error != ERROR_NONE) {
            LOG_E(TAG, "Install of %s failed: %s", id, error_to_string(error));
        }
    }
    if (path_exists(tempPath.c_str()) && file_remove(tempPath.c_str()) != ERROR_NONE) {
        LOG_W(TAG, "Failed to remove %s", tempPath.c_str());
    }
    return error;
}

error_t executeUpdateAll(const Operation& operation) {
    const auto installed = getInstalledPackages();
    tt::std::vector<tt::std::string> ids;
    lock();
    for (const auto& app : collectApps(installed)) {
        if (app.update_available) {
            ids.emplace_back(app.id);
        }
    }
    unlock();

    error_t lastError = ERROR_NONE;
    for (const auto& id : ids) {
        lock();
        const bool stop = state->stopping;
        if (!stop) {
            emitEvent(APP_HUB_EVENT_INSTALLING, operation, id.c_str(), ERROR_NONE);
        }
        unlock();
        if (stop) {
            return ERROR_INVALID_STATE;
        }

        const error_t error = executeInstall(id.c_str());
        if (error != ERROR_NONE) {
            lastError = error;
        }

        lock();
        emitEvent(APP_HUB_EVENT_INSTALLED, operation, id.c_str(), error);
        unlock();
    }
    return lastError;
}

error_t execute(const Operation& operation) {
    switch (operation.type) {
        case APP_HUB_OPERATION_REFRESH:
            return executeRefresh();
        case APP_HUB_OPERATION_INSTALL:
            return executeInstall(operation.app_id);
        case APP_HUB_OPERATION_REMOVE:
            return app_uninstall(operation.app_id);
        case APP_HUB_OPERATION_UPDATE_ALL:
            return executeUpdateAll(operation);
    }
    return ERROR_INVALID_ARGUMENT;
}

int32_t workerMain(void* /*context*/) {
    while (true) {
        lock();
        if (state->stopping) {
            state->workerRunning = false;
            unlock();
            return 0;
        }
        if (state->queue.empty()) {
            unlock();
            uint32_t flags = 0;
            const error_t waited = task_event_group_wait(&state->workerEvents, state->queueBit | state->stopBit, false, &flags, pdMS_TO_TICKS(app_hub_get_worker_idle_timeout_ms()));
            if (waited == ERROR_TIMEOUT) {
                // An operation can be queued between the wait and taking the lock
                lock();
                const bool idle = state->queue.empty();
                if (idle) {
                    state->workerRunning = false;
                }
                unlock();
                if (idle) {
                    return 0;
                }
            }
            continue;
        }

        state->runningOperation = state->queue.front();
        state->queue.pop_front();
        state->operationRunning = true;
        const Operation operation = state->runningOperation;
        emitEvent(getStartedEventType(operation.type), operation, operation.app_id, ERROR_NONE);
        unlock();

        const error_t result = execute(operation);

        lock();
        state->operationRunning = false;
        emitEvent(getFinishedEventType(operation.type), operation, operation.app_id, result);
        unlock();
    }
}

/** Requires the global lock */
error_t ensureWorkerRunning() {
    if (state->workerRunning) {
        return ERROR_NONE;
    }
    if (state->worker != nullptr) {
        // The previous worker cleared workerRunning and exits without taking the lock
        thread_join(state->worker, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(state->worker);
    }
    state->worker = thread_alloc_full("apphub", WORKER_STACK_SIZE, workerMain, nullptr, -1);
    if (state->worker == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    if (thread_start(state->worker) != ERROR_NONE) {
        thread_free(state->worker);
        state->worker = nullptr;
        return ERROR_RESOURCE;
    }
    state->workerRunning = true;
    return ERROR_NONE;
}

error_t enqueue(AppHubOperationType type, const char* id, uint32_t* operationId) {
    if (id != nullptr && (id[0] == '\0' || strlen(id) >= sizeof(PackageId))) {
        return ERROR_INVALID_ARGUMENT;
    }

    if (!lockState()) {
        return ERROR_INVALID_STATE;
    }
    if (!state->serviceRunning) {
        unlock();
        return ERROR_INVALID_STATE;
    }

    const Operation* pending;
    if (type == APP_HUB_OPERATION_REFRESH) {
        pending = findPendingOperationOfKind(true);
    } else {
        pending = findPendingOperationOfKind(false);
        // Installs and removes only conflict with an operation for the same app, or with an update of all apps
        if (type != APP_HUB_OPERATION_UPDATE_ALL && (pending == nullptr || pending->type != APP_HUB_OPERATION_UPDATE_ALL)) {
            pending = findPendingOperation(id);
        }
    }
    if (pending != nullptr) {
        const bool same = pending->type == type && (id == nullptr || strcmp(pending->app_id, id) == 0);
        if (same && operationId != nullptr) {
            *operationId = pending->id;
        }
        unlock();
        return same ? ERROR_NONE : ERROR_RESOURCE_BUSY;
    }

    Operation operation {};
    operation.id = state->nextOperationId++;
    operation.type = type;
    if (id != nullptr) {
        strcpy(operation.app_id, id);
    }

    const error_t error = ensureWorkerRunning();
    if (error == ERROR_NONE) {
        state->queue.push_back(operation);
        task_event_group_signal(&state->workerEvents, state->queueBit);
        if (operationId != nullptr) {
            *operationId = operation.id;
        }
    }
    unlock();
    return error;
}

// endregion

// region Service

void* createService(const ServiceManifest* /*manifest*/) {
    void* memory = memory_alloc_with_policy(sizeof(State), &STATE_MEMORY_POLICY);
    if (memory == nullptr) {
        return nullptr;
    }
    auto* created = new (memory) State();
    lock();
    state = created;
    unlock();
    return created;
}

void destroyService(const ServiceManifest* /*manifest*/, void* data) {
    if (data == nullptr) {
        return;
    }
    auto* destroyed = static_cast<State*>(data);
    lock();
    state = nullptr;
    unlock();
    destroyed->~State();
    memory_free(destroyed);
}

error_t onStart(ServiceInstance* /*instance*/, void* data) {
    if (data == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    task_event_group_construct(&state->workerEvents);
    if (task_event_group_claim_bit(&state->workerEvents, &state->queueBit) != ERROR_NONE ||
        task_event_group_claim_bit(&state->workerEvents, &state->stopBit) != ERROR_NONE) {
        task_event_group_destruct(&state->workerEvents);
        return ERROR_RESOURCE;
    }
    lock();
    state->serviceRunning = true;
    state->stopping = false;
    unlock();
    return ERROR_NONE;
}

void onStop(ServiceInstance* /*instance*/, void* /*data*/) {
    lock();
    state->serviceRunning = false;
    state->stopping = true;
    state->queue.clear();
    Thread* stoppingWorker = state->worker;
    state->worker = nullptr;
    unlock();

    if (stoppingWorker != nullptr) {
        task_event_group_signal(&state->workerEvents, state->stopBit);
        thread_join(stoppingWorker, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(stoppingWorker);
    }

    lock();
    state->workerRunning = false;
    unlock();
    task_event_group_destruct(&state->workerEvents);
}

// endregion

} // namespace

const ServiceManifest app_hub_service_manifest = {
    .id = APP_HUB_SERVICE_ID,
    .create_service = createService,
    .destroy_service = destroyService,
    .on_start = onStart,
    .on_stop = onStop,
};

bool app_hub_is_worker_running() {
    if (!lockState()) {
        return false;
    }
    const bool running = state->workerRunning;
    unlock();
    return running;
}

extern "C" {

// region Apps

error_t app_hub_search(const char* query, AppHubAppVisitorFn visitor, void* context) {
    const auto installed = getInstalledPackages();
    if (!lockState()) {
        return ERROR_INVALID_STATE;
    }
    AppList apps = collectApps(installed);
    std::ranges::sort(apps, lessIgnoringCase);
    for (const auto& app : apps) {
        if (query != nullptr && !containsIgnoringCase(app.name, query) && !containsIgnoringCase(app.id, query)) {
            continue;
        }
        if (!visitor(&app, context)) {
            break;
        }
    }
    unlock();
    return ERROR_NONE;
}

error_t app_hub_get_app(const char* id, AppHubApp* app) {
    const auto installed = getInstalledPackages();
    if (!lockState()) {
        return ERROR_INVALID_STATE;
    }
    const AppList apps = collectApps(installed, id);
    unlock();
    if (apps.empty()) {
        return ERROR_NOT_FOUND;
    }
    *app = apps.front();
    return ERROR_NONE;
}

error_t app_hub_get_details(const char* id, char* description, size_t description_size, AppHubAppDetails* app_details, const AppHubInterrupt* interrupt) {
    AppHubCatalogEntry entry;
    Source source;
    lock();
    const bool found = findCatalogEntry(id, entry, source);
    unlock();
    if (!found) {
        return ERROR_NOT_FOUND;
    }
    AppHubCatalogDetails details;
    const error_t error = downloadInterruptible(interrupt, [&](TaskEventGroup* events, uint32_t stopBits) {
        return fetchDetails(id, source, details, events, stopBits);
    });
    if (error != ERROR_NONE) {
        return error;
    }
    if (details.description.size() >= description_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    strcpy(description, details.description.c_str());
    copyString(app_details->version_name, sizeof(app_details->version_name), details.version_name.c_str());
    app_details->compatible = app_hub_catalog_is_compatible(details);
    return ERROR_NONE;
}

error_t app_hub_get_icon(const char* id, bool mono, char* path, size_t path_size, const AppHubInterrupt* interrupt) {
    AppHubCatalogEntry entry;
    Source source;
    lock();
    const bool found = findCatalogEntry(id, entry, source);
    unlock();
    if (!found) {
        return ERROR_NOT_FOUND;
    }
    char directory[FILE_MAX_PATH_STRING_LENGTH];
    if (!getUserDataPath(ICONS_DIRECTORY_NAME, directory, sizeof(directory))) {
        return ERROR_NOT_FOUND;
    }
    error_t error = ensureDirectory(directory);
    if (error != ERROR_NONE) {
        return error;
    }
    // The version is in the file name, so the icon of an older version of the app is never used
    const std::string iconFile = app_hub_catalog_get_icon_file(id, entry.version_code, mono);
    const std::string cachePath = std::string(directory) + "/" + iconFile;
    if (cachePath.size() >= path_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    if (!path_exists(cachePath.c_str())) {
        if (!network_is_available()) {
            return ERROR_RESOURCE;
        }
        const std::string url = app_hub_catalog_get_download_url(source.url.c_str(), iconFile);
        error = downloadInterruptible(interrupt, [&](TaskEventGroup* events, uint32_t stopBits) {
            return download(url.c_str(), getCertificate(source.official), cachePath.c_str(), events, stopBits);
        });
        if (error != ERROR_NONE) {
            return error;
        }
    }
    strcpy(path, cachePath.c_str());
    return ERROR_NONE;
}

// endregion

// region Operations

bool app_hub_is_busy() {
    if (!lockState()) {
        return false;
    }
    const bool busy = state->operationRunning || !state->queue.empty();
    unlock();
    return busy;
}

error_t app_hub_refresh(uint32_t* operation_id) {
    return enqueue(APP_HUB_OPERATION_REFRESH, nullptr, operation_id);
}

error_t app_hub_install(const char* id, uint32_t* operation_id) {
    return enqueue(APP_HUB_OPERATION_INSTALL, id, operation_id);
}

error_t app_hub_update_all(uint32_t* operation_id) {
    return enqueue(APP_HUB_OPERATION_UPDATE_ALL, nullptr, operation_id);
}

error_t app_hub_remove(const char* id, uint32_t* operation_id) {
    return enqueue(APP_HUB_OPERATION_REMOVE, id, operation_id);
}

// endregion

// region Repositories

error_t app_hub_repository_for_each(AppHubRepositoryVisitorFn visitor, void* context) {
    if (!lockState()) {
        return ERROR_INVALID_STATE;
    }
    RepositoryList repositories;
    loadRepositories(repositories);
    tt::std::vector<error_t> refreshErrors;
    for (const auto& repository : repositories) {
        refreshErrors.push_back(getRefreshError(repository));
    }
    unlock();
    for (size_t i = 0; i < repositories.size(); i++) {
        const auto& repository = repositories[i];
        AppHubRepository result {};
        copyString(result.url, sizeof(result.url), repository.url.c_str());
        result.enabled = repository.enabled;
        result.official = repository.official;
        result.refresh_error = refreshErrors[i];
        if (!visitor(&result, context)) {
            break;
        }
    }
    return ERROR_NONE;
}

error_t app_hub_repository_add(const char* url) {
    tt::std::string normalized;
    if (!normalizeUrl(url, normalized)) {
        return ERROR_INVALID_ARGUMENT;
    }
    return changeRepositories([&normalized](RepositoryList& repositories, bool& changed) {
        for (const auto& repository : repositories) {
            if (repository.url == normalized) {
                return ERROR_ALREADY_EXISTS;
            }
        }
        if (repositories.size() >= APP_HUB_REPOSITORY_MAX_COUNT) {
            return ERROR_OUT_OF_RANGE;
        }
        repositories.push_back({ normalized, true, false });
        // A reset during a removal can leave its catalog file
        char path[FILE_MAX_PATH_STRING_LENGTH];
        if (getCatalogPath(repositories.back(), path, sizeof(path))) {
            file_replace_remove(path);
        }
        // A running refresh can be done with a repository that was removed and added again
        std::erase(state->refreshedUrls, normalized);
        changed = true;
        return ERROR_NONE;
    }, [] {});
}

error_t app_hub_repository_remove(const char* url) {
    Repository removed;
    return changeRepositories([url, &removed](RepositoryList& repositories, bool& changed) {
        auto* repository = findRepository(repositories, url);
        if (repository == nullptr) {
            return ERROR_NOT_FOUND;
        }
        if (repository->official) {
            return ERROR_NOT_ALLOWED;
        }
        removed = *repository;
        repositories.erase(repositories.begin() + (repository - repositories.data()));
        changed = true;
        return ERROR_NONE;
    }, [&removed] {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        if (getCatalogPath(removed, path, sizeof(path))) {
            file_replace_remove(path);
        }
        setRefreshError(removed, ERROR_NONE);
    });
}

error_t app_hub_repository_set_enabled(const char* url, bool enabled) {
    return changeRepositories([url, enabled](RepositoryList& repositories, bool& changed) {
        auto* repository = findRepository(repositories, url);
        if (repository == nullptr) {
            return ERROR_NOT_FOUND;
        }
        changed = repository->enabled != enabled;
        repository->enabled = enabled;
        return ERROR_NONE;
    }, [] {});
}

// endregion

// region Events

error_t app_hub_event_subscribe(AppHubEventSubscription* sub, TaskEventGroup* event_group) {
    uint32_t bit;
    const error_t claimed = task_event_group_claim_bit(event_group, &bit);
    if (claimed != ERROR_NONE) {
        return claimed;
    }

    if (!lockState()) {
        task_event_group_release_bit(event_group, bit);
        return ERROR_INVALID_STATE;
    }
    for (auto* existing = state->subscriptions; existing != nullptr; existing = existing->internal.next) {
        if (existing == sub) {
            unlock();
            task_event_group_release_bit(event_group, bit);
            return ERROR_INVALID_STATE;
        }
    }
    sub->bit = bit;
    sub->internal.event_group = event_group;
    sub->internal.head = 0;
    sub->internal.count = 0;
    sub->internal.next = state->subscriptions;
    state->subscriptions = sub;
    unlock();
    return ERROR_NONE;
}

error_t app_hub_event_unsubscribe(AppHubEventSubscription* sub) {
    error_t result = ERROR_NOT_FOUND;
    if (!lockState()) {
        return result;
    }
    for (auto** link = &state->subscriptions; *link != nullptr; link = &(*link)->internal.next) {
        if (*link == sub) {
            *link = sub->internal.next;
            result = ERROR_NONE;
            break;
        }
    }
    unlock();
    if (result == ERROR_NONE) {
        task_event_group_release_bit(sub->internal.event_group, sub->bit);
    }
    return result;
}

error_t app_hub_event_await(AppHubEventSubscription* sub, TickType_t timeout) {
    const TickType_t start = get_ticks();
    while (true) {
        lock();
        const bool hasEvent = sub->internal.count > 0;
        TaskEventGroup* eventGroup = sub->internal.event_group;
        unlock();
        if (hasEvent) {
            return ERROR_NONE;
        }
        const TickType_t elapsed = get_ticks() - start;
        if (elapsed >= timeout) {
            return ERROR_TIMEOUT;
        }
        // The bit can be left over from an event that was already polled, so the queue is checked again
        task_event_group_wait(eventGroup, sub->bit, false, nullptr, timeout - elapsed);
    }
}

error_t app_hub_event_poll(AppHubEventSubscription* sub, AppHubEvent* event) {
    lock();
    const bool hasEvent = sub->internal.count > 0;
    if (hasEvent) {
        *event = sub->internal.queue[sub->internal.head];
        sub->internal.head = (sub->internal.head + 1) % APP_HUB_EVENT_QUEUE_CAPACITY;
        sub->internal.count--;
    }
    unlock();
    return hasEvent ? ERROR_NONE : ERROR_TIMEOUT;
}

// endregion

}
