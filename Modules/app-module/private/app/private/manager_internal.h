// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/manager.h>
#include <app/start.h>

#include <string>
#include <vector>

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
 * Package-registration variants that do not notify package listeners. Used by the installer
 * so it can publish its registry state (and release its lock) before listeners run.
 */
error_t app_manager_add_package_no_notify(
    const struct PackageManifest* package,
    const char* const* app_ids,
    size_t app_id_count
);
error_t app_manager_remove_package_no_notify(const char* package_id);

/** Runs the package listeners after the matching no_notify calls, outside the install lock. */
void app_manager_notify_package_listeners(void);

/**
 * Stores the modules that are loaded on demand for a package. Called after the package record
 * was registered; an empty list means the package has no lazy modules.
 */
void app_manager_register_package_modules(
    const char* package_id,
    const std::string& install_dir,
    const std::vector<std::string>& lazy_binaries
);

/**
 * Records the extension metadata for an app that was registered with app_manager_add().
 * Kept separate from AppManifest so the public app ABI doesn't grow.
 */
void app_manager_register_app_extras(const struct AppManifestBinding* binding);

#ifdef __cplusplus
}
#endif
