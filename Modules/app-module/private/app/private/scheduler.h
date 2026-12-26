// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/manifest.h>
#include <app/start.h>

#include <tactility/error.h>

/**
 * Owns per-app task lifecycle on behalf of app_manager_*(). AppLoaderApi implementations
 * stay task-agnostic; all of xTaskCreate()/vTaskDelete() happens here, as a plain FreeRTOS task
 * (not TactilityKernel's Thread wrapper). Every app instance gets its own dedicated task for its
 * entire lifetime - no task is ever reused for a different instance.
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Loads and starts an app instance: spawns a dedicated task that calls
 * AppLoaderApi::load()/run(), marking the instance ACTIVE for the duration of run().
 * @param[in] app_instance_id id already allocated in the ledger for this instance
 * @param[in] context describes what to start and how (location/stack/argc/argv). @a
 * context->argv is deep-copied internally (see app_arguments_copy()), so it and the strings it
 * points to may be freed/go out of scope immediately after this call returns.
 * @retval ERROR_CANCELLED the instance was stopped while it was loading
 */
error_t app_scheduler_start(AppInstanceId app_instance_id, const struct AppStartContext* context);

/** @return the completion signal for a new ledger entry, or nullptr when out of memory */
struct AppCompletionSignal* app_completion_create(void);

/**
 * Closes the fds of an app instance that ended or failed to start, removes it from the ledger
 * and wakes everyone that waits for it in app_scheduler_stop().
 */
void app_instance_finish(AppInstanceId app_instance_id);

/**
 * Permanently stops an app instance and waits for it to end. An instance that is running gets APP_EVENT_CLOSE,
 * one that is still loading doesn't run anymore: its start fails with ERROR_CANCELLED.
 * @retval ERROR_TIMEOUT the instance didn't end in time. It is still in the ledger and ends later.
 */
error_t app_scheduler_stop(AppInstanceId app_instance_id, TickType_t join_timeout);

// app_scheduler_current_app_id() is public - see app/scheduler.h.

/** Makes the calling task part of @a app_instance_id, for a task that an app instance created (see app/resources.h). */
void app_scheduler_set_current_app_id(AppInstanceId app_instance_id);

/** @return true when called from the main task of an app instance, which app_scheduler_exit_current() can end */
bool app_scheduler_is_main_task(void);

#ifdef __cplusplus
}
#endif
