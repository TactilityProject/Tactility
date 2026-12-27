// SPDX-License-Identifier: Apache-2.0
#include <app/install.h>

#include <app/manager.h>
#include <app/package_manifest.h>

#include <app/private/binary_path.h>
#include <app/private/fs.h>
#include <app/private/ledger.h>
#include <app/private/manager_internal.h>
#include <app/private/manifest_set.h>
#include <app/private/module_loader.h>
#include <app/private/package_manifest_parsing.h>

#include <tactility/Allocator.hpp>

#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <tarlet.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

constexpr auto* TAG = "app_install";

namespace {

// region Filesystem helpers (app-module may not depend upward on Tactility::file; see
// app_metadata_parsing.cpp for the same constraint applied to properties-file loading)

std::string last_path_segment(const std::string& path) {
    auto index = path.find_last_of('/');
    return index == std::string::npos ? path : path.substr(index + 1);
}

// Rejects ".." components, so a crafted tar entry can't extract outside destination_path (CWE-22).
bool is_tar_entry_path_safe(const std::string& path) {
    if (path.empty()) {
        return false;
    }

    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        size_t length = (slash == std::string::npos ? path.size() : slash) - start;
        if (path.compare(start, length, "..") == 0) {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }

    return true;
}

// mkdir -p.
bool ensure_directory(const std::string& path) {
    if (path.empty() || app_fs_is_directory(path)) {
        return true;
    }

    bool created = mkdir(path.c_str(), 0777) == 0 || errno == EEXIST;
    if (!created) {
        return false;
    }

    return app_fs_is_directory(path);
}

bool ensure_directory_recursive(const std::string& path) {
    for (size_t index = path.find('/', 1); index != std::string::npos; index = path.find('/', index + 1)) {
        if (!ensure_directory(path.substr(0, index))) {
            return false;
        }
    }
    return ensure_directory(path);
}

bool delete_recursively(const std::string& path) {
    LOG_I(TAG, "Deleting %s...", path.c_str());
    return app_fs_delete_recursively(path);
}

/** @return true when the directory holds at least one file */
bool has_file(const std::string& path) {
    DIR* directory = opendir(path.c_str());
    if (directory == nullptr) {
        return false;
    }
    bool found = false;
    while (const dirent* entry = readdir(directory)) {
        if (entry->d_name[0] != '.' && app_fs_is_file(path + "/" + entry->d_name)) {
            found = true;
            break;
        }
    }
    closedir(directory);
    return found;
}

bool get_app_install_directory(std::string& out_path) {
    char root[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    out_path = std::string(root) + "/app";
    return true;
}

// Next to the directory with the installed packages, which is scanned at boot. Moving a package needs the same file system.
constexpr auto* STAGING_DIRECTORY = "/app_install/staging";
constexpr auto* BACKUP_DIRECTORY = "/app_install/backup";

/** @param[in] name one of the constants above */
bool get_work_directory(const char* name, std::string& out_path) {
    char root[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    out_path = std::string(root) + name;
    return true;
}

// endregion

// region Tar extraction (ported from the old Tactility::app AppInstall.cpp)

bool untar_file(tarlet* archive, const tarlet_entry* entry, const std::string& destination_path) {
    auto absolute_path = destination_path + "/" + entry->metadata.path;
    auto parent_path = absolute_path.substr(0, absolute_path.find_last_of('/'));
    if (!ensure_directory_recursive(parent_path)) {
        LOG_E(TAG, "Can't find or create directory %s", parent_path.c_str());
        return false;
    }

    if (!tarlet_read_contents_to_file(archive, entry, absolute_path.c_str())) {
        LOG_E(TAG, "Failed to write data to %s", absolute_path.c_str());
        return false;
    }

    // Note: fchmod() doesn't exist on ESP-IDF and chmod() does nothing on that platform.
    chmod(absolute_path.c_str(), entry->metadata.mode);

    return true;
}

bool untar_directory(const tarlet_entry* entry, const std::string& destination_path) {
    return ensure_directory_recursive(destination_path + "/" + entry->metadata.path);
}

bool untar(const std::string& tar_path, const std::string& destination_path) {
    tarlet archive {};
    if (tarlet_open(tar_path.c_str(), &archive) != 0) {
        LOG_E(TAG, "Failed to open %s", tar_path.c_str());
        return false;
    }

    bool success = true;
    tarlet_entry entry {};
    int read_result;
    while ((read_result = tarlet_read_entry(&archive, &entry)) == 0) {
        LOG_I(TAG, "Extracting %s", entry.metadata.path);
        if (!is_tar_entry_path_safe(entry.metadata.path)) {
            LOG_E(TAG, "Rejecting unsafe tar entry path: %s", entry.metadata.path);
            success = false;
            break;
        }
        if (entry.metadata.type == TARLET_DIRECTORY) {
            if (std::strcmp(entry.metadata.name, ".") == 0 || std::strcmp(entry.metadata.name, "..") == 0 || std::strcmp(entry.metadata.name, "/") == 0) {
                continue;
            }
            success = untar_directory(&entry, destination_path);
        } else if (entry.metadata.type == TARLET_REGULAR) {
            success = untar_file(&archive, &entry, destination_path);
        } else {
            LOG_E(TAG, "Unsupported entry type: %d", static_cast<int>(entry.metadata.type));
            success = false;
        }

        if (!success) {
            LOG_E(TAG, "Failed to extract %s", entry.metadata.path);
            break;
        }
    }
    if (read_result == TARLET_ERROR) {
        LOG_E(TAG, "%s can't be read, is damaged or is incomplete", tar_path.c_str());
        success = false;
    }

    tarlet_close(&archive);
    return success;
}

// endregion

// region Staging-path lock: at most one caller may clean up/populate a given staging_path at a
// time, keyed by source basename. The HTTP server and app tasks can call app_install_package()
// concurrently, e.g. two uploads sharing a source basename; without this lock, one call's
// cleanup could delete or overwrite the staging directory another call is still extracting into.

struct StagingLock {
    Mutex mutex {};
    int refcount = 0;
};

struct StagingLockTable {
    std::unordered_map<std::string, std::unique_ptr<StagingLock>> locks;
    Mutex table_mutex {};

    StagingLockTable() { mutex_construct(&table_mutex); }
};

StagingLockTable& staging_lock_table() {
    static StagingLockTable table;
    return table;
}

// Blocks until any other caller staging @a path has released it, then locks it for this caller.
// Must be paired with exactly one release_staging_lock(path) call.
void acquire_staging_lock(const std::string& path) {
    auto& table = staging_lock_table();
    mutex_lock(&table.table_mutex);
    auto iterator = table.locks.find(path);
    if (iterator == table.locks.end()) {
        auto lock = std::make_unique<StagingLock>();
        mutex_construct(&lock->mutex);
        iterator = table.locks.emplace(path, std::move(lock)).first;
    }
    StagingLock* lock = iterator->second.get();
    lock->refcount++;
    mutex_unlock(&table.table_mutex);

    mutex_lock(&lock->mutex);
}

// Erases the table entry once nothing references it anymore, so the table doesn't grow forever
// across installs with distinct basenames (e.g. unique upload temp names).
void release_staging_lock(const std::string& path) {
    auto& table = staging_lock_table();
    mutex_lock(&table.table_mutex);
    auto iterator = table.locks.find(path);
    if (iterator == table.locks.end()) {
        mutex_unlock(&table.table_mutex);
        return;
    }
    StagingLock* lock = iterator->second.get();
    mutex_unlock(&lock->mutex);
    if (--lock->refcount == 0) {
        table.locks.erase(iterator);
    }
    mutex_unlock(&table.table_mutex);
}

// endregion

// region Installed-package registry

// Owns the AppManifests (via AppManifestSet) that app_manager's ledger only keeps non-owning pointers to.
struct InstalledPackageRecord {
    std::string path;   // install directory
    AppManifestSet owned;

    InstalledPackageRecord(std::string install_path, const AppManifestBinding* bindings, size_t count)
        : path(std::move(install_path)), owned(path, bindings, count) {}
};

struct InstallRegistry {
    std::unordered_map<std::string, std::unique_ptr<InstalledPackageRecord>> apps;
    Mutex mutex {};

    InstallRegistry() { mutex_construct(&mutex); }
};

InstallRegistry& install_registry() {
    static InstallRegistry registry;
    return registry;
}

// Registers every AppManifest in @a bindings (@a count of them) with app_manager_add(), taking
// ownership of their backing location strings, then registers @a package itself.
// @warning Caller must hold install_registry().mutex.
error_t register_installed_package_locked(const PackageManifest& package, const std::string& install_path, const AppManifestBinding* bindings, size_t count) {
    auto& registry = install_registry();

    auto record = std::make_unique<InstalledPackageRecord>(install_path, bindings, count);
    auto& manifests = record->owned.manifests;

    // Checked before anything is replaced: an installed app of another package keeps its id
    for (size_t i = 0; i < count; i++) {
        if (app_manager_app_is_owned_by_other_package(manifests[i].id, package.id)) {
            LOG_E(TAG, "App '%s' is installed by another package already", manifests[i].id);
            return ERROR_ALREADY_EXISTS;
        }
    }

    for (size_t i = 0; i < count; i++) {
        // The caller's earlier uninstall_locked() call is meant to have already cleared any stale registration for this id
        // (e.g. left over from app_manager_install_path_scan()'s separate registry),
        // but that call happens before the package is even extracted / the binaries moved into place; remove once more
        // right before add, so a duplicate id can never turn a filesystem-level install success into a reported failure.
        // Only if installed (APP_LOCATION_PATH) - never steal a built-in's id.
        AppManifest existing {};
        if (app_manager_find_manifest(manifests[i].id, &existing) == ERROR_NONE && existing.location.type == APP_LOCATION_PATH) {
            app_manager_remove(manifests[i].id);
        }

        error_t add_result = app_manager_add(&manifests[i]);
        if (add_result != ERROR_NONE) {
            LOG_E(TAG, "Failed to register app '%s': %s", manifests[i].id, error_to_string(add_result));
            // All-or-nothing: unregister whatever this package already added before failing.
            for (size_t j = 0; j < i; j++) {
                app_manager_remove(manifests[j].id);
            }
            return add_result;
        }
    }

    std::vector<const char*> app_id_ptrs;
    app_id_ptrs.reserve(count);
    for (size_t i = 0; i < count; i++) {
        app_id_ptrs.push_back(manifests[i].id);
    }
    app_manager_remove_package(package.id);
    error_t add_package_result = app_manager_add_package(&package, app_id_ptrs.data(), app_id_ptrs.size());
    if (add_package_result != ERROR_NONE) {
        LOG_E(TAG, "Failed to register package '%s': %s", package.id, error_to_string(add_package_result));
        for (size_t i = 0; i < count; i++) {
            app_manager_remove(manifests[i].id);
        }
        return add_package_result;
    }

    // The apps that can start also open their files
    if (app_package_manifest_is_runnable(&package)) {
        for (size_t i = 0; i < count; i++) {
            app_manager_set_file_extensions_of(&bindings[i]);
        }
    }

    registry.apps[package.id] = std::move(record);
    return ERROR_NONE;
}

// Stops every currently-running instance of the manifest identified by @a manifest_id. Collects
// matching instance ids while holding the ledger lock, then calls app_manager_stop() on each after
// releasing it: that call bound-joins the instance's thread, which must not happen while the
// ledger mutex (also taken by the instance's own thread_main()) is held, or the two threads would
// deadlock each other.
// Returns ERROR_RESOURCE_BUSY when one of them keeps running.
error_t stop_all_instances_of(const char* manifest_id) {
    std::vector<uint32_t> instance_ids;

    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    for (const auto& [id, record]: ledger.instances) {
        if (record.manifestId == manifest_id) {
            instance_ids.push_back(id);
        }
    }
    mutex_unlock(&ledger.mutex);

    error_t result = ERROR_NONE;
    for (uint32_t id: instance_ids) {
        if (app_manager_stop(id) != ERROR_NONE) {
            LOG_E(TAG, "App %s is still running", manifest_id);
            result = ERROR_RESOURCE_BUSY;
        }
    }
    return result;
}

/**
 * Stops the apps of a package, unloads its modules and removes its registrations. The files stay.
 * Caller must already hold install_registry().mutex
 * @param[out] path the install directory of the package
 */
error_t unregister_locked(const std::string& package_id, std::string& path) {
    auto& registry = install_registry();
    auto iterator = registry.apps.find(package_id);
    if (iterator == registry.apps.end()) {
        // A package that was registered by a scan is not part of the install registry
        return app_manager_install_path_release(package_id.c_str(), path);
    }

    app_manager_set_package_starts_blocked(package_id.c_str(), true);
    // First, because the apps of a package can use its modules
    error_t result = ERROR_NONE;
    for (const auto& manifest : iterator->second->owned.manifests) {
        result = stop_all_instances_of(manifest.id);
        if (result != ERROR_NONE) {
            break;
        }
    }
    if (result == ERROR_NONE) {
        // Before the rest, because a module that is in use makes this fail before anything is removed
        result = app_module_loader_unload_package(package_id);
    }
    if (result != ERROR_NONE) {
        app_manager_set_package_starts_blocked(package_id.c_str(), false);
        return result;
    }

    for (const auto& manifest : iterator->second->owned.manifests) {
        // Can't uninstall in-memory apps
        if (manifest.location.type != APP_LOCATION_PATH) {
            continue;
        }
        app_manager_remove(manifest.id);
    }
    app_manager_remove_package(package_id.c_str());
    path = iterator->second->path;
    registry.apps.erase(iterator);
    return ERROR_NONE;
}

// Caller must already hold install_registry().mutex
error_t uninstall_locked(const std::string& package_id) {
    if (!install_registry().apps.contains(package_id)) {
        return ERROR_NOT_FOUND;
    }
    std::string path;
    const error_t result = unregister_locked(package_id, path);
    if (result == ERROR_NONE) {
        delete_recursively(path);
    }
    return result;
}

/**
 * Registers the package in @a path again after its update failed, like a scan at boot does.
 * Caller must already hold install_registry().mutex
 */
void register_again_locked(const std::string& path) {
    const auto manifest_path = path + "/manifest.properties";
    PackageManifest package {};
    std::vector<AppManifestBinding, tt::OptExternalAllocator<AppManifestBinding>> bindings;
    std::vector<std::string> module_binaries;
    if (app_package_manifest_parse_into(manifest_path.c_str(), package, bindings) != ERROR_NONE ||
        app_package_manifest_parse_module_binaries(manifest_path.c_str(), module_binaries) != ERROR_NONE ||
        register_installed_package_locked(package, path, bindings.data(), bindings.size()) != ERROR_NONE) {
        LOG_E(TAG, "Failed to register the previous version in %s", path.c_str());
        return;
    }
    if (!app_package_manifest_is_runnable(&package) || module_binaries.empty()) {
        return;
    }
    if (!app_package_manifest_can_load_modules(&package) ||
        app_module_loader_load_package(package.id, path, module_binaries) != ERROR_NONE) {
        LOG_E(TAG, "Failed to load the modules of the previous version of %s", package.id);
        app_manager_set_package_modules_failed(package.id);
    }
}

/** Puts the previous version back in @a final_path. Caller must already hold install_registry().mutex */
bool restore_backup_locked(const std::string& backup_path, const std::string& final_path) {
    if (app_fs_is_directory(final_path) && !delete_recursively(final_path)) {
        LOG_E(TAG, "Failed to delete %s", final_path.c_str());
        return false;
    }
    if (rename(backup_path.c_str(), final_path.c_str()) != 0) {
        LOG_E(TAG, "Failed to restore %s", final_path.c_str());
        return false;
    }
    return true;
}

/**
 * Deletes the previous version. It is moved first, because a backup that exists is restored and must be complete.
 * @return false when the backup is still there
 */
bool discard_backup(const std::string& backup_path, const std::string& discarded_path) {
    delete_recursively(discarded_path);
    if (rename(backup_path.c_str(), discarded_path.c_str()) != 0) {
        LOG_E(TAG, "Failed to discard %s, it will be restored at the next boot", backup_path.c_str());
        return false;
    }
    delete_recursively(discarded_path);
    return true;
}

// endregion

} // namespace

extern "C" {

error_t app_get_install_path(const char* app_id, char* path, size_t path_size) {
    if (path_size == 0) {
        return ERROR_BUFFER_OVERFLOW;
    }
    path[0] = '\0';

    std::string app_parent_path;
    if (!get_app_install_directory(app_parent_path)) {
        return ERROR_NOT_FOUND;
    }

    int written = std::snprintf(path, path_size, "%s/%s", app_parent_path.c_str(), app_id);
    if (written < 0 || static_cast<size_t>(written) >= path_size) {
        path[0] = '\0';
        return ERROR_BUFFER_OVERFLOW;
    }

    return ERROR_NONE;
}

static error_t install_package(const char* source_path, const char* expected_package_id) {
    LOG_I(TAG, "Installing app package from %s", source_path);

    std::string app_parent_path;
    if (!get_app_install_directory(app_parent_path)) {
        return ERROR_NOT_FOUND;
    }

    if (!ensure_directory_recursive(app_parent_path)) {
        LOG_E(TAG, "Failed to create %s", app_parent_path.c_str());
        return ERROR_NOT_FOUND;
    }

    auto source_name = last_path_segment(source_path);
    if (source_name.empty() || source_name == "." || source_name == "..") {
        LOG_E(TAG, "Invalid source path %s", source_path);
        return ERROR_INVALID_ARGUMENT;
    }
    std::string staging_parent_path;
    std::string backup_parent_path;
    if (!get_work_directory(STAGING_DIRECTORY, staging_parent_path) || !get_work_directory(BACKUP_DIRECTORY, backup_parent_path) ||
        !ensure_directory_recursive(staging_parent_path) || !ensure_directory_recursive(backup_parent_path)) {
        LOG_E(TAG, "Failed to create the install directories");
        return ERROR_NOT_FOUND;
    }

    auto staging_path = staging_parent_path + "/" + source_name;
    acquire_staging_lock(staging_path);

    delete_recursively(staging_path);

    if (!untar(source_path, staging_path)) {
        LOG_E(TAG, "Failed to extract %s", source_path);
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return ERROR_NOT_FOUND;
    }

    auto manifest_path = staging_path + "/manifest.properties";
    if (!app_fs_is_file(manifest_path)) {
        LOG_E(TAG, "Manifest not found at %s", manifest_path.c_str());
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return ERROR_INVALID_ARGUMENT;
    }

    PackageManifest package {};
    std::vector<AppManifestBinding, tt::OptExternalAllocator<AppManifestBinding>> app_bindings;
    if (app_package_manifest_parse_into(manifest_path.c_str(), package, app_bindings) != ERROR_NONE) {
        LOG_E(TAG, "Install failed: invalid manifest");
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return ERROR_INVALID_ARGUMENT;
    }

    if (expected_package_id != nullptr && strcmp(package.id, expected_package_id) != 0) {
        LOG_E(TAG, "Install failed: expected package %s, but this is %s", expected_package_id, package.id);
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return ERROR_INVALID_ARGUMENT;
    }

    // A package with binaries needs them for this platform, whatever its manifest claims
    if (app_fs_is_directory(staging_path + "/bin") && !has_file(app_resolve_platform_binary_directory(staging_path))) {
        LOG_E(TAG, "Install failed: %s has no binaries for this platform", package.id);
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return ERROR_NOT_SUPPORTED;
    }

    std::vector<std::string> module_binaries;
    error_t module_result = app_package_manifest_parse_module_binaries(manifest_path.c_str(), module_binaries);
    if (module_result != ERROR_NONE) {
        LOG_E(TAG, "Install failed: invalid module entries");
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return module_result;
    }

    if (!module_binaries.empty() && !app_package_manifest_can_load_modules(&package)) {
        LOG_E(TAG, "Install failed: the modules of %s are built for SDK \"%s\", this firmware is %s", package.id, package.target_sdk, TT_VERSION);
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        return ERROR_NOT_SUPPORTED;
    }

    auto& registry = install_registry();
    mutex_lock(&registry.mutex);

    // Refused before anything is replaced or moved into place. Checked with the registry locked,
    // so another install can't register one of these ids between this check and the registration.
    for (const auto& binding : app_bindings) {
        if (app_manager_app_is_owned_by_other_package(binding.manifest.id, package.id)) {
            LOG_E(TAG, "Install failed: app '%s' is installed by another package already", binding.manifest.id);
            delete_recursively(staging_path);
            release_staging_lock(staging_path);
            mutex_unlock(&registry.mutex);
            return ERROR_ALREADY_EXISTS;
        }
        AppManifest existing {};
        if (app_manager_find_manifest(binding.manifest.id, &existing) == ERROR_NONE && existing.location.type != APP_LOCATION_PATH) {
            LOG_E(TAG, "Install failed: app '%s' is part of the firmware", binding.manifest.id);
            delete_recursively(staging_path);
            release_staging_lock(staging_path);
            mutex_unlock(&registry.mutex);
            return ERROR_ALREADY_EXISTS;
        }
    }

    // The files of the previous version are kept until the new one works. This also removes its registrations.
    std::string previous_path;
    error_t replace_result = unregister_locked(package.id, previous_path);
    if (replace_result != ERROR_NONE && replace_result != ERROR_NOT_FOUND) {
        LOG_E(TAG, "Install failed: the installed %s can't be replaced: %s", package.id, error_to_string(replace_result));
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        mutex_unlock(&registry.mutex);
        return replace_result;
    }

    const auto final_path = app_parent_path + "/" + package.id;
    const auto backup_path = backup_parent_path + "/" + package.id;

    error_t install_result = ERROR_NONE;
    // Whether the new version stays registered, although the install failed
    bool is_registered = false;
    // From an earlier restore that failed. The backup is complete, while the installed version might not be.
    const bool had_backup = app_fs_is_directory(backup_path);
    const bool is_restored = had_backup && restore_backup_locked(backup_path, final_path);
    if (is_restored) {
        previous_path = final_path;
    }
    if (had_backup && !is_restored) {
        delete_recursively(staging_path);
        // Can be incomplete now
        previous_path.clear();
        install_result = ERROR_RESOURCE;
    } else if (app_fs_is_directory(final_path) && rename(final_path.c_str(), backup_path.c_str()) != 0) {
        LOG_E(TAG, "Failed to rename \"%s\" to \"%s\"", final_path.c_str(), backup_path.c_str());
        delete_recursively(staging_path);
        install_result = ERROR_RESOURCE;
    } else {
        const bool has_backup = app_fs_is_directory(backup_path);
        if (rename(staging_path.c_str(), final_path.c_str()) != 0) {
            LOG_E(TAG, "Failed to rename \"%s\" to \"%s\"", staging_path.c_str(), final_path.c_str());
            delete_recursively(staging_path);
            install_result = ERROR_NOT_FOUND;
        } else {
            // app_bindings.size(), not package.app_manifest_count - the safe bound to index by.
            install_result = register_installed_package_locked(package, final_path, app_bindings.data(), app_bindings.size());
            if (install_result == ERROR_NONE && app_package_manifest_is_runnable(&package)) {
                install_result = app_module_loader_load_package(package.id, final_path, module_binaries);
                if (install_result != ERROR_NONE) {
                    LOG_E(TAG, "Install failed: modules of %s did not load", package.id);
                    std::string failed_path;
                    is_registered = unregister_locked(package.id, failed_path) != ERROR_NONE;
                    if (is_registered) {
                        app_manager_set_package_modules_failed(package.id);
                    }
                }
            }
        }

        if (install_result == ERROR_NONE) {
            if (has_backup && !discard_backup(backup_path, staging_path)) {
                // The new version works until the next boot
                is_registered = true;
                install_result = ERROR_RESOURCE;
            }
        } else if (is_registered) {
            LOG_E(TAG, "%s is still in use. The previous version is restored at the next boot.", package.id);
        } else if (has_backup) {
            if (!restore_backup_locked(backup_path, final_path)) {
                previous_path.clear();
            }
        } else {
            delete_recursively(final_path);
        }
    }

    if (install_result != ERROR_NONE && !is_registered && !previous_path.empty()) {
        register_again_locked(previous_path);
    }
    release_staging_lock(staging_path);
    mutex_unlock(&registry.mutex);

    return install_result;
}

static std::atomic<int> active_install_count = 0;
static std::atomic<uint32_t> started_install_count = 0;

static error_t install_and_count(const char* source_path, const char* expected_package_id) {
    started_install_count++;
    active_install_count++;
    const error_t result = install_package(source_path, expected_package_id);
    active_install_count--;
    return result;
}

error_t app_install(const char* source_path) {
    return install_and_count(source_path, nullptr);
}

error_t app_install_package(const char* source_path, const char* package_id) {
    return install_and_count(source_path, package_id);
}

bool app_install_is_active(void) {
    return active_install_count > 0;
}

uint32_t app_install_get_started_count(void) {
    return started_install_count;
}

error_t app_uninstall(const char* app_id) {
    LOG_I(TAG, "Uninstalling app %s", app_id);

    auto& registry = install_registry();
    mutex_lock(&registry.mutex);
    error_t error = uninstall_locked(app_id);
    if (error == ERROR_NOT_FOUND) {
        // With the registry locked, because an install can replace a scanned package
        error = app_manager_install_path_uninstall(app_id);
    }
    mutex_unlock(&registry.mutex);

    if (error == ERROR_NONE) {
        LOG_I(TAG, "Uninstalled %s", app_id);
    } else {
        LOG_I(TAG, "Uninstalling %s failed: %s", app_id, error_to_string(error));
    }

    return error;
}

} // extern "C"

void app_install_recover() {
    std::string app_parent_path;
    std::string staging_parent_path;
    std::string backup_parent_path;
    if (!get_app_install_directory(app_parent_path) || !get_work_directory(STAGING_DIRECTORY, staging_parent_path) ||
        !get_work_directory(BACKUP_DIRECTORY, backup_parent_path)) {
        return;
    }

    // An install holds the lock from the creation of a backup until it is gone, so these are from interrupted installs
    auto& registry = install_registry();
    mutex_lock(&registry.mutex);
    std::vector<std::string> backups;
    app_fs_list_direct_subdirectories(backup_parent_path, backups);
    for (const auto& backup : backups) {
        LOG_W(TAG, "An install was interrupted, restoring %s", backup.c_str());
        restore_backup_locked(backup, app_parent_path + "/" + last_path_segment(backup));
    }
    mutex_unlock(&registry.mutex);

    std::vector<std::string> stagings;
    app_fs_list_direct_subdirectories(staging_parent_path, stagings);
    auto& table = staging_lock_table();
    mutex_lock(&table.table_mutex);
    for (const auto& staging : stagings) {
        if (!table.locks.contains(staging)) {
            delete_recursively(staging);
        }
    }
    mutex_unlock(&table.table_mutex);
}
