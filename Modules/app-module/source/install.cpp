// SPDX-License-Identifier: Apache-2.0
#include <app/install.h>

#include <app/manager.h>
#include <app/private/install_paths.h>
#include <app/private/manager_internal.h>
#include <app/package_manifest.h>

#include <app/private/fs.h>
#include <app/private/ledger.h>
#include <app/private/manager_internal.h>
#include <app/private/manifest_set.h>
#include <app/private/module_loader.h>
#include <app/private/package_manifest_parsing.h>

#include <tactility/Allocator.hpp>

#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/recursive_mutex.h>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <minitar.h>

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

bool get_app_install_directory(std::string& out_path) {
    char root[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    out_path = std::string(root) + "/app";
    return true;
}

// endregion

// region Tar extraction (ported from the old Tactility::app AppInstall.cpp)

bool untar_file(minitar* archive, const minitar_entry* entry, const std::string& destination_path) {
    auto absolute_path = destination_path + "/" + entry->metadata.path;
    auto parent_path = absolute_path.substr(0, absolute_path.find_last_of('/'));
    if (!ensure_directory_recursive(parent_path)) {
        LOG_E(TAG, "Can't find or create directory %s", parent_path.c_str());
        return false;
    }

    if (!minitar_read_contents_to_file(archive, entry, absolute_path.c_str())) {
        LOG_E(TAG, "Failed to write data to %s", absolute_path.c_str());
        return false;
    }

    // Note: fchmod() doesn't exist on ESP-IDF and chmod() does nothing on that platform.
    chmod(absolute_path.c_str(), entry->metadata.mode);

    return true;
}

bool untar_directory(const minitar_entry* entry, const std::string& destination_path) {
    return ensure_directory_recursive(destination_path + "/" + entry->metadata.path);
}

bool untar(const std::string& tar_path, const std::string& destination_path) {
    // minitar aborts on a file that isn't made of 512-byte blocks, e.g. a truncated or non-tar file
    struct stat file_stat {};
    if (stat(tar_path.c_str(), &file_stat) != 0 || file_stat.st_size % 512 != 0) {
        LOG_E(TAG, "%s isn't a valid tar archive", tar_path.c_str());
        return false;
    }

    minitar archive {};
    if (minitar_open(tar_path.c_str(), &archive) != 0) {
        LOG_E(TAG, "Failed to open %s", tar_path.c_str());
        return false;
    }

    bool success = true;
    minitar_entry entry {};
    while (minitar_read_entry(&archive, &entry) == 0) {
        LOG_I(TAG, "Extracting %s", entry.metadata.path);
        if (!is_tar_entry_path_safe(entry.metadata.path)) {
            LOG_E(TAG, "Rejecting unsafe tar entry path: %s", entry.metadata.path);
            success = false;
            break;
        }
        if (entry.metadata.type == MTAR_DIRECTORY) {
            if (std::strcmp(entry.metadata.name, ".") == 0 || std::strcmp(entry.metadata.name, "..") == 0 || std::strcmp(entry.metadata.name, "/") == 0) {
                continue;
            }
            success = untar_directory(&entry, destination_path);
        } else if (entry.metadata.type == MTAR_REGULAR) {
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

    minitar_close(&archive);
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
    /** app id -> package install directory, independent of where the binary lives. */
    std::unordered_map<std::string, std::string> app_paths;
    // Recursive: package listeners run while the registry is locked and may look up
    // app/package paths, which lock this same mutex.
    RecursiveMutex mutex {};

    InstallRegistry() { recursive_mutex_construct(&mutex); }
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
    // Publish the client directory mappings before the package registration can reach a
    // listener. Listeners run after the caller releases the install registry lock, but the
    // mappings must already be consistent by then.
    for (size_t i = 0; i < count; i++) {
        registry.app_paths[manifests[i].id] = install_path;
    }

    app_manager_remove_package_no_notify(package.id);
    error_t add_package_result = app_manager_add_package_no_notify(&package, app_id_ptrs.data(), app_id_ptrs.size());
    if (add_package_result != ERROR_NONE) {
        LOG_E(TAG, "Failed to register package '%s': %s", package.id, error_to_string(add_package_result));
        for (size_t i = 0; i < count; i++) {
            registry.app_paths.erase(manifests[i].id);
            app_manager_remove(manifests[i].id);
        }
        return add_package_result;
    }

    // Only publish the binaries/extensions once the package owns them: a handler must never be
    // selectable while its package record (and compatibility flag) is still missing.
    for (size_t i = 0; i < count; i++) {
        app_manager_register_app_extras(&bindings[i]);
    }

    registry.apps[package.id] = std::move(record);
    return ERROR_NONE;
}

/**
 * Looks up the package install directory of an app id. Unlike the binary path, this is
 * valid when the app's binary is shared from another package.
 */
bool app_install_find_app_path_internal(const char* app_id, std::string& out_path) {
    auto& registry = install_registry();
    recursive_mutex_lock(&registry.mutex);
    const auto iterator = registry.app_paths.find(app_id);
    const bool found = iterator != registry.app_paths.end();
    if (found) {
        out_path = iterator->second;
    }
    recursive_mutex_unlock(&registry.mutex);
    return found;
}

// Stops every currently-running instance of the manifest identified by @a manifest_id. Collects
// matching instance ids while holding the ledger lock, then calls app_manager_stop() on each after
// releasing it: that call bound-joins the instance's thread, which must not happen while the
// ledger mutex (also taken by the instance's own thread_main()) is held, or the two threads would
// deadlock each other.
void stop_all_instances_of(const char* manifest_id) {
    std::vector<uint32_t> instance_ids;

    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    for (const auto& [id, record]: ledger.instances) {
        if (record.manifestId == manifest_id) {
            instance_ids.push_back(id);
        }
    }
    mutex_unlock(&ledger.mutex);

    for (uint32_t id: instance_ids) {
        app_manager_stop(id);
    }
}

// Caller must already hold install_registry().mutex
error_t uninstall_locked(const std::string& package_id) {
    auto& registry = install_registry();
    auto iterator = registry.apps.find(package_id);
    if (iterator == registry.apps.end()) {
        return ERROR_NOT_FOUND;
    }

    // First, because a module that is in use makes the whole uninstall fail before anything changed
    error_t unload_result = app_module_loader_unload_package(package_id);
    if (unload_result != ERROR_NONE) {
        return unload_result;
    }

    for (const auto& manifest : iterator->second->owned.manifests) {
        registry.app_paths.erase(manifest.id);
        // Can't uninstall in-memory apps
        if (manifest.location.type != APP_LOCATION_PATH) {
            continue;
        }
        stop_all_instances_of(manifest.id);
        app_manager_remove(manifest.id);
    }
    app_manager_remove_package_no_notify(package_id.c_str());
    delete_recursively(iterator->second->path);
    registry.apps.erase(iterator);
    app_manager_forget_scanned_package(package_id.c_str(), nullptr, 0);

    return ERROR_NONE;
}

// endregion

} // namespace

bool app_install_find_app_path(const char* app_id, std::string& out_path) {
    return app_install_find_app_path_internal(app_id, out_path);
}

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

static error_t install_package(const char* source_path) {
    AppPackageLifecycleGuard lifecycle_guard;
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
    auto staging_path = app_parent_path + "/" + source_name;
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

    auto& registry = install_registry();
    recursive_mutex_lock(&registry.mutex);

    // Refused before anything is replaced or moved into place. Checked with the registry locked,
    // so another install can't register one of these ids between this check and the registration.
    for (const auto& binding : app_bindings) {
        if (app_manager_app_is_owned_by_other_package(binding.manifest.id, package.id)) {
            LOG_E(TAG, "Install failed: app '%s' is installed by another package already", binding.manifest.id);
            delete_recursively(staging_path);
            release_staging_lock(staging_path);
            recursive_mutex_unlock(&registry.mutex);
            return ERROR_ALREADY_EXISTS;
        }
    }

    // Replace any previous installation of this package - this also handles the app_manager
    // registrations of its old AppManifests, so there's no separate app_manager_remove() needed
    // here (register_installed_package_locked() below still defends against a stale registration
    // per individual id, e.g. one left by app_manager_install_path_scan()'s separate registry).
    error_t replace_result = uninstall_locked(package.id);
    // Modules of a package that was registered by a scan are not part of the install registry
    if (replace_result == ERROR_NOT_FOUND) {
        replace_result = app_module_loader_unload_package(package.id);
    }
    if (replace_result != ERROR_NONE) {
        LOG_E(TAG, "Install failed: the installed %s can't be replaced: %s", package.id, error_to_string(replace_result));
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        recursive_mutex_unlock(&registry.mutex);
        return replace_result;
    }

    auto final_path = app_parent_path + "/" + package.id;
    delete_recursively(final_path);

    if (rename(staging_path.c_str(), final_path.c_str()) != 0) {
        LOG_E(TAG, "Failed to rename \"%s\" to \"%s\"", staging_path.c_str(), final_path.c_str());
        delete_recursively(staging_path);
        release_staging_lock(staging_path);
        recursive_mutex_unlock(&registry.mutex);
        app_manager_notify_package_listeners();
        return ERROR_NOT_FOUND;
    }
    release_staging_lock(staging_path);

    // app_bindings.size(), not package.app_manifest_count - the safe bound to index by.
    error_t add_result = register_installed_package_locked(package, final_path, app_bindings.data(), app_bindings.size());
    if (add_result == ERROR_NONE) {
        std::vector<std::string> module_binaries;
        std::vector<bool> module_lazy;
        error_t module_result = app_package_manifest_parse_module_binaries(
            (final_path + "/manifest.properties").c_str(),
            module_binaries,
            &module_lazy
        );
        std::vector<std::string> eager_modules;
        std::vector<std::string> lazy_modules;
        for (size_t i = 0; i < module_binaries.size(); i++) {
            if (i < module_lazy.size() && module_lazy[i]) {
                lazy_modules.push_back(module_binaries[i]);
            } else {
                eager_modules.push_back(module_binaries[i]);
            }
        }
        if (module_result == ERROR_NONE) {
            app_manager_register_package_modules(package.id, final_path, lazy_modules);
        }
        if (module_result == ERROR_NONE && app_package_manifest_is_compatible(&package)) {
            module_result = app_module_loader_load_package(package.id, final_path, eager_modules);
        }
        if (module_result != ERROR_NONE) {
            LOG_E(TAG, "Install failed: modules of %s did not load", package.id);
            uninstall_locked(package.id);
            add_result = module_result;
        }
    }
    recursive_mutex_unlock(&registry.mutex);
    if (add_result == ERROR_NONE) {
        // The installed package now owns this directory; a boot-scan record for the same id
        // would otherwise outlive a later uninstall and resolve a stale binary path. Keep the
        // app ids this install provides, so their ledger entries survive the record.
        std::vector<const char*> keep_app_ids;
        keep_app_ids.reserve(app_bindings.size());
        for (const auto& binding : app_bindings) {
            keep_app_ids.push_back(binding.manifest.id);
        }
        app_manager_forget_scanned_package(package.id, keep_app_ids.data(), keep_app_ids.size());
    }
    // The previous package (if any) and this one changed while the registry was locked; the
    // listeners run now, without it, and see the final mappings.
    app_manager_notify_package_listeners();

    return add_result;
}

static std::atomic<int> active_install_count = 0;
static std::atomic<uint32_t> started_install_count = 0;

error_t app_install(const char* source_path) {
    started_install_count++;
    active_install_count++;
    const error_t result = install_package(source_path);
    active_install_count--;
    return result;
}

bool app_install_is_active(void) {
    return active_install_count > 0;
}

uint32_t app_install_get_started_count(void) {
    return started_install_count;
}

error_t app_uninstall(const char* app_id) {
    AppPackageLifecycleGuard lifecycle_guard;
    LOG_I(TAG, "Uninstalling app %s", app_id);

    auto& registry = install_registry();
    recursive_mutex_lock(&registry.mutex);
    error_t error = uninstall_locked(app_id);
    recursive_mutex_unlock(&registry.mutex);

    if (error == ERROR_NONE) {
        app_manager_notify_package_listeners();
    } else if (error == ERROR_NOT_FOUND) {
        error = app_manager_install_path_uninstall(app_id);
    }

    if (error == ERROR_NONE) {
        LOG_I(TAG, "Uninstalled %s", app_id);
    } else {
        LOG_I(TAG, "Uninstalling %s failed: %s", app_id, error_to_string(error));
    }

    return error;
}

} // extern "C"
