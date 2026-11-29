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
