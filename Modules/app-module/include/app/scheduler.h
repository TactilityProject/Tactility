// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>

#include <tactility/code_range.h>
#include <tactility/error.h>

#include <stdbool.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @return the app_instance_id of whichever app instance's task is calling this (every app
 * instance's task stashes it in its own thread-local storage when it starts), or 0 if called
 * from a task that isn't a running app instance. An app's own main() typically calls this once,
 * near the top, to learn its own instance id - see e.g. app_event_subscribe()/
 * window_manager_create(), both of which need it.
 */
AppInstanceId app_scheduler_current_app_id(void);

/**
 * Ends the calling app instance as if its main() returned @a status, by ending its task in place.
 * The calling frames are never resumed. Like std::exit(), automatic objects are not destroyed
 * (the simulator's thread exit may still destroy them). Memory the app allocated is not freed.
 * Returns only when not called from an app instance's own main task, or while app_scheduler_block_exit() applies.
 */
void app_scheduler_exit_current(int32_t status);

/** @return true when @a file is the stdin that the calling app instance started with, which is closed when the instance ends */
bool app_scheduler_owns_file(const FILE* file);

enum AppInstancePhase {
    /** Right before the app runs */
    APP_INSTANCE_PHASE_STARTING,
    /** The app returned or exited. Tasks that it created can still be running. */
    APP_INSTANCE_PHASE_ENDING,
    /** The tasks of the app ended, and its code is still loaded. Remove everything that refers to the app here. */
    APP_INSTANCE_PHASE_ENDED,
    /** The code of the app was unloaded */
    APP_INSTANCE_PHASE_UNLOADED,
};

struct AppInstanceInfo {
    AppInstanceId id;
    /** The id of the app's manifest, empty for an app that was started from a location without a manifest */
    const char* app_id;
    /** The code that is unloaded when this instance ends, empty when no code is unloaded */
    struct CodeRange code;
};

/** Called on the task of the app instance. Pass it to app_scheduler_add_listener(). */
typedef void (*AppInstanceListener)(const struct AppInstanceInfo* info, enum AppInstancePhase phase);

#define APP_INSTANCE_LISTENER_LIMIT 4

/**
 * Adds a function that is called when an app instance starts and ends, e.g. to load the resources it needs.
 * Listeners are called in the order in which they were added, and are never removed. Adding one again does nothing.
 * @retval ERROR_RESOURCE there are APP_INSTANCE_LISTENER_LIMIT listeners already
 */
error_t app_scheduler_add_listener(AppInstanceListener listener);

/**
 * Until app_scheduler_allow_exit(), the calling task can't end its app: app_scheduler_exit_current() returns.
 * For code that calls functions of apps while it holds locks. Calls can be nested.
 */
void app_scheduler_block_exit(void);

void app_scheduler_allow_exit(void);

#ifdef __cplusplus
}
#endif
