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
 * Finds a provider package's directory in either registry, so a shared binary works whether
 * the provider was installed to the data path or scanned from another mount.
 */
bool app_paths_find_package_install_directory(const char* package_id, std::string& out_path);
