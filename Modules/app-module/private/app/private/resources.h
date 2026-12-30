// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>

#include <tactility/code_range.h>
#include <tactility/error.h>

#include <stdint.h>

/** How long an app's own tasks get to end by themselves after its main task ended, before they're deleted. */
constexpr uint32_t APP_CLEANUP_TASK_GRACE_MS = 1000;

/**
 * Starts tracking the tasks and timers of @a app_instance_id (see app/resources.h).
 * @param[in] code the code of the app
 * @param[in] cleanup also track its memory, files and directories (APP_MANIFEST_FLAG_CLEANUP)
 */
error_t app_resources_register(AppInstanceId app_instance_id, const CodeRange& code, bool cleanup);

/**
 * First phase of releasing what @a app_instance_id left behind: its tasks are deleted after @a grace_ms,
 * and no new ones can start. Must run before the app's binary is unloaded, as they run its code.
 * Until app_resources_release(), the calling task's own calls are tracked for the instance,
 * so what the binary's static destructors free or close while it's unloaded is no longer tracked.
 * Called by the instance's own task, after it left the instance.
 */
void app_resources_release_tasks(AppInstanceId app_instance_id, uint32_t grace_ms);

/**
 * Lets another task than the one that called app_resources_release_tasks() unload the app's binary and call app_resources_release().
 * Call it on that task, before the binary is unloaded.
 */
void app_resources_continue_release(AppInstanceId app_instance_id);

/** Stops the FreeRTOS timers of @a app_instance_id for good, and waits for a callback that is running. Must run before the app's binary is unloaded. */
void app_resources_stop_timers(AppInstanceId app_instance_id);

/**
 * Second phase: stops tracking @a app_instance_id, deletes its timers, closes its files, directories and fds and frees its memory.
 * Must run after the app's binary is unloaded, on the task that called app_resources_release_tasks() or app_resources_continue_release().
 */
void app_resources_release(AppInstanceId app_instance_id);

/**
 * While one exists, what the calling thread allocates, opens and creates isn't attributed to the app instance it belongs to.
 * For running the code of kernel modules, whose resources outlive the app that happens to load or start them.
 */
class AppTrackingPause {
public:
    AppTrackingPause();
    ~AppTrackingPause();
    AppTrackingPause(const AppTrackingPause&) = delete;
    AppTrackingPause& operator=(const AppTrackingPause&) = delete;
};

/** @return true when the calls of the calling thread count for @a app_instance_id, so not while it has an AppTrackingPause. Only call this from a task. */
bool app_tracking_is_for(AppInstanceId app_instance_id);
