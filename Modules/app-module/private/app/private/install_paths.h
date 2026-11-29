// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

/**
 * Looks up the package install directory of an app id in the install registry.
 * The binary can be shared from another package, so it cannot always be inferred
 * from the app's binary path.
 */
bool app_install_find_app_path(const char* app_id, std::string& out_path);

/** Same lookup for packages registered by the boot-time install path scan. */
bool app_manager_find_scanned_app_path(const char* app_id, std::string& out_path);

/** Looks up a package install directory (not an app id) in the install registry. */
bool app_install_find_package_path(const char* package_id, std::string& out_path);

/** Same lookup for packages registered by the boot-time install path scan. */
bool app_manager_find_scanned_package_path(const char* package_id, std::string& out_path);

/**
 * Drops a package from the boot-scan registry after app_install() takes over its directory.
 * Without this, a later uninstall of the installed package would fall back to the stale scan
 * record and the scheduler could resolve a path that no longer exists.
 *
 * @param[in] keep_app_ids app ids now owned by the installed package; their ledger entries
 * must survive. Every other app id from the scanned record is unregistered first, so the
 * ledger never points into the record that is about to be freed.
 */
void app_manager_forget_scanned_package(
    const char* package_id,
    const char* const* keep_app_ids,
    size_t keep_app_id_count
);

/**
 * Serializes package takeover, uninstall and scan mutation. Acquire before the install or
 * scan registry locks; it is recursive so an uninstall can fall back to the scan uninstall.
 */
void app_package_lifecycle_lock(void);
void app_package_lifecycle_unlock(void);

struct AppPackageLifecycleGuard {
    AppPackageLifecycleGuard() { app_package_lifecycle_lock(); }
    ~AppPackageLifecycleGuard() { app_package_lifecycle_unlock(); }
    AppPackageLifecycleGuard(const AppPackageLifecycleGuard&) = delete;
    AppPackageLifecycleGuard& operator=(const AppPackageLifecycleGuard&) = delete;
};

/**
 * Finds a provider package's directory in either registry, so a shared binary works whether
 * the provider was installed to the data path or scanned from another mount.
 */
bool app_paths_find_package_install_directory(const char* package_id, std::string& out_path);
