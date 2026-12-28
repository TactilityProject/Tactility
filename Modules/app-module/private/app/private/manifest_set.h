// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/private/binary_path.h>

#include <tactility/Allocator.hpp>

#include <string>
#include <vector>

/**
 * Copies of a manifest hold the pointer to its path, and can be in use when the app is updated or uninstalled.
 * So a path is stored once and never freed.
 * @return a copy of @a path that stays valid, the same one for equal paths
 */
const char* app_manifest_intern_path(const std::string& path);

/**
 * Owns AppManifest copies that app_manager's ledger only holds non-owning pointers to. Built once and never resized.
 * OptExternalAllocator since this is off the app start/stop hot path, so PSRAM is fine.
 */
struct AppManifestSet {
    std::vector<AppManifest, tt::OptExternalAllocator<AppManifest>> manifests;

    AppManifestSet(const std::string& install_dir, const AppManifestBinding* bindings, size_t count) {
        manifests.resize(count);
        for (size_t i = 0; i < count; i++) {
            manifests[i] = bindings[i].manifest;
            const char* path = app_manifest_intern_path(app_resolve_binary_path(install_dir, bindings[i].binary));
            manifests[i].location = { APP_LOCATION_PATH, const_cast<char*>(path) };
        }
    }
};
