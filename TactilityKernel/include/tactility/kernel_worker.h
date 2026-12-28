// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * A function that runs on the kernel worker task, for work that shouldn't run on the task that requests it, such as
 * device transitions that a timer or a bus transport task starts.
 * The task has its stack in external RAM, so the function must not access the internal flash (NVS, preferences,
 * partitions or file systems on it). Hand that work to file_ops (<tactility/file_ops.h>).
 * The context must stay valid until the function has run.
 * device_start() and device_stop() run on the caller's task, so a driver callback that the function causes can start
 * and stop child devices directly. The function must not wait for work that it queues on the worker, as that work only
 * runs after it returns.
 */
typedef void (*kernel_worker_fn_t)(void* context);

/**
 * Queues a function on the kernel worker task, which runs the queued functions one at a time in the order they were
 * queued. Starts the task on first use.
 * @param[in] work the function to run
 * @param[in] context passed to @a work
 * @retval ERROR_OUT_OF_MEMORY the task couldn't be created
 * @retval ERROR_NONE on success
 * @return otherwise the error of dispatcher_dispatch()
 */
error_t kernel_worker_queue(kernel_worker_fn_t work, void* context);

/** @return true when called from the kernel worker task */
bool kernel_worker_is_current(void);

#ifdef __cplusplus
}
#endif
