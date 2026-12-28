// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Resource tracking for apps with a binary. Their tasks and timers are always tracked, their memory, files and directories
 * only when their manifest sets APP_MANIFEST_FLAG_CLEANUP.
 * The platform's hooks for an app binary's own calls report what it acquires and releases here.
 * Every function does nothing when the calling task's app instance doesn't track the resource.
 */

/**
 * Ends a task that was still running when its app's main task ended.
 * @param[in] force whether to end a task that holds a mutex too, which stays locked then
 * @return false when the task holds a mutex and @a force is false. The task keeps running then.
 */
typedef bool (*AppResourceTaskDelete)(void* handle, bool force);

/** Waits for a task that AppResourceTaskDelete only asked to end, so it no longer runs app code. */
typedef void (*AppResourceTaskJoin)(void* handle);

/**
 * Creates a task.
 * @param[in] context as passed to app_resources_create_task()
 * @param[out] out_handle identifies the task, also when untracking it
 * @return true on success
 */
typedef bool (*AppResourceTaskCreate)(void* context, void** out_handle);

/**
 * The lock of the resource tracking, implemented by the platform module (app-esp32-module or app-posix-module).
 * It's recursive, as app_resources_create_task() holds it while the platform creates a task.
 * Every thread that calls the functions below can take it, also one that isn't a FreeRTOS task.
 */
void app_resources_lock(void);
void app_resources_unlock(void);

/** @return the calling task's app instance if it tracks its resources, 0 otherwise */
AppInstanceId app_resources_current_app(void);

/**
 * @return the app instance that @a code belongs to, 0 when it isn't the code of an app.
 * Use this for functions that the system calls: an app can also register them from a task that isn't its own, such as the LVGL task.
 */
AppInstanceId app_resources_owner_of(const void* code);

/**
 * Makes the calling task part of @a app_instance_id, so its own calls are tracked for that instance too.
 * Called first thing by a task an app created, with the id from app_resources_current_app() of the creating task.
 * @return false when @a app_instance_id no longer tracks its resources: its binary may be unloaded, so the task must end without running app code
 */
bool app_resources_enter_task(AppInstanceId app_instance_id);

/**
 * Like app_resources_enter_task(), but the calling thread's calls are only tracked for @a app_instance_id:
 * it doesn't become part of the instance otherwise. For a thread that isn't a FreeRTOS task.
 */
bool app_resources_enter_thread(AppInstanceId app_instance_id);

/**
 * Makes the calling thread's calls count for @a app_instance_id instead of its own app, for a system function that calls the code of another app.
 * Restore the returned value right after it.
 * @param[in] app_instance_id the app, or 0 for the app that the thread belongs to
 * @return the previous value
 */
AppInstanceId app_resources_set_thread_app(AppInstanceId app_instance_id);

void app_resources_track_alloc(void* ptr);
void app_resources_untrack_alloc(void* ptr);

void app_resources_track_fd(int fd);
void app_resources_untrack_fd(int fd);

void app_resources_track_file(FILE* file);
void app_resources_untrack_file(FILE* file);

void app_resources_track_dir(DIR* dir);
void app_resources_untrack_dir(DIR* dir);

/**
 * Calls @a create and tracks the task it created, before that task can untrack itself.
 * @param[in] app_instance_id the app instance that the task belongs to
 * @param[in] delete_task ends the task if it's still running after the grace period
 * @param[in] join_task nullable, called after @a delete_task, when the task deletion is asynchronous
 * @return the result of @a create
 */
bool app_resources_create_task(AppInstanceId app_instance_id, AppResourceTaskCreate create, void* context, AppResourceTaskDelete delete_task, AppResourceTaskJoin join_task);

/**
 * Tracks what a new task reads before it runs the code of the app, allocated with malloc(). The task untracks and frees it.
 * It's freed with the app when the task was deleted before that, also without APP_MANIFEST_FLAG_CLEANUP.
 * @param[in] app_instance_id the app that the task belongs to, which isn't always the calling one
 */
void app_resources_track_task_start(AppInstanceId app_instance_id, void* start);
void app_resources_untrack_task_start(AppInstanceId app_instance_id, void* start);

/** Called by a task that is ending by itself, or by whoever ends it. */
void app_resources_untrack_task(void* handle);

/** @param[in] handle the TimerHandle_t of a FreeRTOS timer */
void app_resources_track_timer(AppInstanceId app_instance_id, void* handle);

/**
 * Sends a command to a FreeRTOS timer for an app, and stops tracking the timer when its deletion was accepted.
 * After app_resources_stop_timers(), a tracked timer can't be started, and is deleted by app_resources_release().
 * Don't call it from an interrupt.
 * @param[in] handle the TimerHandle_t of a tracked or other timer
 * @param[in] command one of the tmrCOMMAND_ constants for tasks
 * @param[in] value the argument of the command
 * @param[in] timeout how many ticks to wait for space in the queue of the timer task
 * @return pdPASS or pdFAIL
 */
int32_t app_resources_send_timer_command(void* handle, int32_t command, uint32_t value, uint32_t timeout);

#ifdef __cplusplus
}
#endif
