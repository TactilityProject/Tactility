// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>
#include <app/manifest.h>
#include <app/package_manifest.h>
#include <app/stream.h>

#include <tactility/error.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Register an app manifest.
 * @retval ERROR_INVALID_ARGUMENT a manifest with the same id is already registered
 * @retval ERROR_NONE on success
 */
error_t app_manager_add(const struct AppManifest* manifest);

/**
 * Unregister a previously-added manifest.
 * @retval ERROR_NOT_FOUND no manifest with this id is registered
 * @retval ERROR_NONE on success
 */
error_t app_manager_remove(const char* id);

/**
 * @param[out] out_manifest set to a copy of the manifest on success
 * @retval ERROR_NOT_FOUND no manifest with this id is registered
 * @retval ERROR_NONE on success
 */
error_t app_manager_find_manifest(const char* id, struct AppManifest* out_manifest);

/**
 * Finds a registered app that can open files with @a extension (case-insensitive). When more
 * than one app registers the same extension, the lowest app id wins.
 * @param[out] out_app_id the handler's app id on success
 * @retval ERROR_NOT_FOUND no app registered this extension
 * @retval ERROR_NONE on success
 */
error_t app_manager_find_extension_handler(const char* extension, AppId* out_app_id);

/**
 * Finds the registered handler for a file path's extension (the text after its last dot).
 * @retval ERROR_NOT_FOUND no handler or no extension
 * @retval ERROR_NONE @a out_app_id is set
 */
error_t app_manager_find_file_handler(const char* path, AppId* out_app_id);

/**
 * Calls `@a` visitor once for every registered manifest. Iteration order is unspecified.
 * `@warning` `@a` visitor runs with app-module's internal registry lock held. Do not call any
 * app_manager_*() function from inside `@a` visitor - copy out what you need and act on it after
 * this call returns.
 */
typedef void (*AppManifestVisitorFn)(const struct AppManifest* manifest, void* context);
void app_manager_for_each_manifest(AppManifestVisitorFn visitor, void* context);

/**
 * Registers a package for enumeration via app_manager_for_each_package(). Separate from
 * registering its apps - the caller still calls app_manager_add() for each AppManifest.
 * @param[in] app_ids the ids of the AppManifest(s) this package registered
 * @retval ERROR_INVALID_ARGUMENT a package with the same id is already registered
 * @retval ERROR_NONE on success
 */
error_t app_manager_add_package(const struct PackageManifest* package, const char* const* app_ids, size_t app_id_count);

/**
 * Unregisters a previously-added package. Does not touch its apps' own registrations.
 * @retval ERROR_NOT_FOUND no package with this id is registered
 * @retval ERROR_NONE on success
 */
error_t app_manager_remove_package(const char* package_id);

/**
 * Called after a package was registered or unregistered, on the thread that changed it and with no
 * app-module lock held. Must not block: signal another task and return.
 */
typedef void (*AppPackageListenerFn)(void* context);

/**
 * Registers a listener for app_manager_add_package() and app_manager_remove_package().
 * The listener runs synchronously on the thread that changes the package. Read-only path
 * lookups (app_paths_get_install_directory/app_paths_get_assets_directory) are safe;
 * installing or uninstalling a package from a listener is not.
 * @retval ERROR_ALREADY_EXISTS the same listener and context are registered already
 * @retval ERROR_NONE on success
 */
error_t app_manager_add_package_listener(AppPackageListenerFn listener, void* context);

/**
 * Unregisters a listener added with app_manager_add_package_listener(). Does nothing when it isn't registered.
 * Waits for a notification that is running, so the listener and its context are no longer used when this returns.
 * A listener that is removed by another listener during a notification is not called afterwards either.
 * Don't call it while holding a lock that the listener needs.
 */
void app_manager_remove_package_listener(AppPackageListenerFn listener, void* context);

/**
 * @param[out] out_package set to a copy of the package on success
 * @retval ERROR_NOT_FOUND no package with this id is registered
 * @retval ERROR_NONE on success
 */
error_t app_manager_find_package(const char* package_id, struct PackageSummary* out_package);

/** One registered package, handed to AppPackageVisitorFn - see app_manager_for_each_package(). */
struct AppPackage {
    struct PackageSummary package;
    /** The result of app_package_manifest_is_compatible() when the package was registered. */
    bool compatible;
    /** How many entries @a app_ids points to. */
    size_t app_id_count;
    /** Valid only for the duration of the app_manager_for_each_package() call that produced
     * this - copy out what's needed before returning from the visitor. */
    const char* const* app_ids;
};

typedef void (*AppPackageVisitorFn)(const struct AppPackage* pkg, void* context);

/**
 * Calls @a visitor once for every registered package. Iteration order is unspecified.
 * @warning Same threading contract as app_manager_for_each_manifest(): runs with an internal
 * lock held - do not call any app_manager_*() function from inside @a visitor.
 */
void app_manager_for_each_package(AppPackageVisitorFn visitor, void* context);

/** One fd-to-stream binding for app_start_with_streams() (app/start.h). Every field is passed
 * through to app_stream_subscribe() as-is; see its own doc for the ownership contracts. */
struct AppStreamBinding {
    int producer_fd;
    struct AppStream* stream;
    void* buffer;
    size_t buffer_capacity;
    struct TaskEventGroup* event_group;
    /** Applied while subscribing, before the child task is created - a child's main() can run to
     * completion before app_start_with_context() even returns, so setting this on the stream
     * afterwards can already be too late. {0, 0} (the default) leaves it unset. */
    struct AppWindowSize window_size;
    /** A second fd to alias onto this same stream (see app_stream_bind_alias_fd()), bound in the
     * same pre-task-creation window as the subscribe above. -1 binds no alias; unlike the other
     * fields above, this one has no zero-valued "off" state (0 is a real fd, stdin), so every
     * initializer must set it explicitly rather than relying on an omitted-field default. */
    int alias_fd;
};

/**
 * Stop an app instance permanently. Emits APP_EVENT_CLOSE and bound-waits for its task to exit
 * if it was running.
 * @warning Must not be called from the instance's own task (it bound-waits via thread_join(),
 * which asserts against joining yourself) - an app closes itself by returning from its own
 * AppMainFn/AppLoaderApi::run(), not by calling this on itself.
 */
error_t app_manager_stop(AppInstanceId app_instance_id);

/** @return the instance's current state, or APP_INSTANCE_STATE_STOPPED if the id is unknown. */
AppInstanceState app_manager_get_state(AppInstanceId app_instance_id);

/**
 * @param[out] out_app_instance_id set to the instance id of the topmost currently-Active app -
 * the most recently started of whichever instances are Active (a modal child launched via
 * app_start_for_result() (app/start.h) stays Active alongside its parent while shown, so this
 * correctly picks the child, not the parent, while a dialog is up).
 * @retval ERROR_NOT_FOUND no app is Active
 * @retval ERROR_NONE on success
 */
error_t app_manager_get_topmost_instance_id(AppInstanceId* out_app_instance_id);

/**
 * Same as app_manager_get_topmost_instance_id(), but resolves straight to the topmost app's
 * manifest id string.
 * @param[out] buffer always NULL-terminated on return, even on failure (empty string if
 * @a buffer_size == 0 - nothing is written in that case; otherwise at least "" is written)
 * @retval ERROR_NOT_FOUND no app is Active
 * @retval ERROR_BUFFER_OVERFLOW @a buffer_size is too small to hold the id (including the NULL
 * terminator)
 * @retval ERROR_NONE on success
 */
error_t app_manager_get_topmost_app_id(char* buffer, size_t buffer_size);

/**
 * Resolves an instance id to the manifest id of the app it was started from.
 *
 * Use this instead of app_manager_get_topmost_app_id() when a component needs its own app's
 * identity: the topmost app can change while a dialog or another instance is started, while the
 * instance id is stable for the lifetime of the task.
 *
 * @param[in] app_instance_id the instance id (see app_scheduler_current_app_id())
 * @param[out] buffer always NULL-terminated on return, even on failure (empty string if
 * @a buffer_size == 0 - nothing is written in that case; otherwise at least "" is written)
 * @retval ERROR_NOT_FOUND the instance is unknown, or it has no manifest (a location-only start)
 * @retval ERROR_BUFFER_OVERFLOW @a buffer_size is too small to hold the id (including the NULL
 * terminator)
 * @retval ERROR_NONE on success
 */
error_t app_manager_get_app_id(AppInstanceId app_instance_id, char* buffer, size_t buffer_size);

/**
 * Loads a package's on-demand modules (manifest `module.N.lazy=true`) if they are not loaded yet.
 *
 * A package can ship modules that must be loaded after another module (the Lua runtime module
 * needs LVGL, and package modules are otherwise loaded during the boot scan, before LVGL starts).
 * Such a package marks the module lazy; its apps call this before resolving the module's symbols.
 * Idempotent, and safe to call from any task.
 *
 * @retval ERROR_NONE the modules are loaded, or the package has no lazy modules
 * @retval ERROR_NOT_FOUND the package is not installed
 * @retval ERROR_NOT_SUPPORTED the package is marked incompatible with this device
 * @return the module loader's error when loading failed
 */
error_t app_module_load_package(const char* package_id);

/**
 * @param[in] app_id the manifest id of an app
 * @return true when an instance of the app is starting or active, whether or not it is the topmost app
 */
bool app_manager_is_running(const char* app_id);

/**
 * @param[in] app_id the manifest id of an app
 * @param[out] out_app_instance_id the most recently started instance of the app that is starting or active
 * @retval ERROR_NOT_FOUND when no instance of the app is starting or active
 */
error_t app_manager_find_running_instance(const char* app_id, AppInstanceId* out_app_instance_id);

/**
 * Registers @a path as a directory to scan for app manifests - each direct subdirectory of
 * @a path is expected to hold a manifest.properties (see app/package_manifest.h), matching the
 * layout app_install() creates ({install dir}/{package id}/manifest.properties), though this is not
 * install/uninstall - it only ever adds/removes manifest registrations, never touches files on
 * disk or running instances. No-op if @a path is already registered. Does not scan immediately -
 * call app_manager_install_path_scan() to do that.
 * @retval ERROR_NONE on success
 */
error_t app_manager_install_path_add(const char* path);

/**
 * Scans every path registered via app_manager_install_path_add(): registers
 * (app_manager_add()) any direct subdirectory with a valid manifest.properties that isn't
 * already registered, and unregisters (app_manager_remove() only - does not stop it if running,
 * does not delete anything) any manifest a previous scan registered whose directory has since
 * disappeared. Safe to call repeatedly (e.g. after an SD card is mounted/unmounted).
 */
void app_manager_install_path_scan(void);

/**
 * Uninstalls an app that was registered via app_manager_install_path_scan() (i.e. discovered on
 * disk, not installed via app_install()). Stops running instances, removes the manifest
 * registration, and deletes the app directory. Returns ERROR_NOT_FOUND if the app id is not in
 * the scan registry.
 */
error_t app_manager_install_path_uninstall(const char* app_id);

#ifdef __cplusplus
}
#endif
