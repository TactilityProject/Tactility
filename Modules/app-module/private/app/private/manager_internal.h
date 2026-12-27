// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/manager.h>
#include <app/start.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Shared core behind every app_start*() (app/manager.h) and app_execute*()
 * (app/execute.h) entry point: allocates an instance id, installs @a context->bindings into the
 * new instance's fd table, then starts it via app_scheduler_start() (which deep-copies @a
 * context->argv itself). @a context->manifest may be NULL for a location-based start with no manifest.
 * @retval ERROR_INVALID_ARGUMENT @a context->binding_count is nonzero but @a context->bindings is NULL
 * @retval ERROR_NOT_FOUND no AppLoaderApi is registered for @a context->location.type
 * @retval ERROR_OUT_OF_RANGE a binding's producer_fd is out of range
 * @retval ERROR_RESOURCE a binding's event_group has no free bits left to claim
 * @retval ERROR_NONE on success
 */
error_t app_manager_start_internal(const struct AppStartContext* context, AppInstanceId* out_app_instance_id);

/**
 * @return true if a registered package other than @a package_id lists @a app_id
 */
bool app_manager_app_is_owned_by_other_package(const char* app_id, const char* package_id);

/**
 * An app built for another SDK version may still work, so only the other requirements keep it from starting.
 * @return true when the package is compatible apart from its target_sdk
 */
bool app_package_manifest_is_runnable(const struct PackageManifest* manifest);

/**
 * Modules use the structs of the kernel and other modules, so they only load when they were built for this SDK version (ADR 0023).
 * @return true when the target_sdk of the package is set and compatible with this firmware
 */
bool app_package_manifest_can_load_modules(const struct PackageManifest* manifest);

/** Keeps the apps of a registered package from starting, because its modules failed to load. */
void app_manager_set_package_modules_failed(const char* package_id);

/**
 * Keeps the apps of a registered package from starting while it is removed. Instances that started before are in the ledger
 * when this returns, so the caller can stop them.
 */
void app_manager_set_package_starts_blocked(const char* package_id, bool blocked);

/** Registers the AppManifestBinding::extensions of an app that was added with app_manager_add(). */
void app_manager_set_file_extensions_of(const struct AppManifestBinding* binding);

#ifdef __cplusplus
}

#include <string>

/**
 * Forgets a package that app_manager_install_path_scan() registered, because an installed one replaces it: stops its
 * apps, unloads its modules and removes its registrations. Its files stay.
 * @param[out] path the directory of the package
 * @retval ERROR_NOT_FOUND no scan registered this package
 * @retval ERROR_NONE on success
 * @return otherwise the reason why its apps can't be stopped or its modules can't be unloaded, with its registrations still in place
 */
error_t app_manager_install_path_release(const char* package_id, std::string& path);

/**
 * Restores the previous version of packages whose install was interrupted, e.g. by a reset, and deletes what
 * interrupted installs extracted. Call it before the installed packages are scanned.
 */
void app_install_recover();
#endif
