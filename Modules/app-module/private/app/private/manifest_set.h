// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/install.h>
#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/private/binary_path.h>

#include <tactility/Allocator.hpp>
#include <tactility/paths.h>

#include <string>
#include <vector>

/**
 * Owns AppManifest copies (and their backing location-path strings) that app_manager's ledger
 * only holds non-owning pointers to. Built once and never resized:
 * AppManifest::location.location points into `locations`, which a reallocation would dangle.
 * OptExternalAllocator since this is off the app start/stop hot path, so PSRAM is fine.
 */
struct AppManifestSet {
    std::vector<AppManifest, tt::OptExternalAllocator<AppManifest>> manifests;
    std::vector<std::string, tt::OptExternalAllocator<std::string>> locations;

    AppManifestSet(const std::string& install_dir, const AppManifestBinding* bindings, size_t count) {
        manifests.resize(count);
        locations.resize(count);
        for (size_t i = 0; i < count; i++) {
            manifests[i] = bindings[i].manifest;

            std::string binary_directory = install_dir;
            if (bindings[i].binary_package[0] != '\0') {
                char shared_path[FILE_MAX_PATH_STRING_LENGTH];
                if (app_get_install_path(
                        bindings[i].binary_package,
                        shared_path,
                        sizeof(shared_path)
                    ) == ERROR_NONE) {
                    binary_directory = shared_path;
                }
            }

            locations[i] = app_resolve_binary_path(binary_directory, bindings[i].binary);
            manifests[i].location = { APP_LOCATION_PATH, const_cast<char*>(locations[i].c_str()) };
        }
    }
};
