// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/private/binary_path.h>
#include <app/private/install_paths.h>

#include <tactility/Allocator.hpp>

#include <cstring>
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
            std::memcpy(manifests[i].binary, bindings[i].binary, sizeof(manifests[i].binary));
            std::memcpy(
                manifests[i].binary_package,
                bindings[i].binary_package,
                sizeof(manifests[i].binary_package)
            );

            std::string binary_directory = install_dir;
            if (bindings[i].binary_package[0] != '\0') {
                std::string shared_path;
                // Looks in both the installed and the boot-scanned registries, and records the
                // provider's actual location (which can be on another mount).
                if (app_paths_find_package_install_directory(bindings[i].binary_package, shared_path)) {
                    binary_directory = shared_path;
                }
            }

            locations[i] = app_resolve_binary_path(binary_directory, bindings[i].binary);
            manifests[i].location = { APP_LOCATION_PATH, const_cast<char*>(locations[i].c_str()) };
        }
    }
};
