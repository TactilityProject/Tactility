// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/freertos/task.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** How long the deletion of a task waits for the task to release its mutexes */
#define TASK_MUTEX_WAIT_MS 1000

/**
 * Suspends another task before it's deleted, unless it holds a mutex, which would stay locked forever.
 * The locks of the C library are mutexes too on ESP32.
 * @warning Only for tasks that are deleted: a wait of the task can end early, also when this returns false.
 * @return false when the task holds a mutex. It keeps running then.
 */
bool task_suspend_unless_locked(TaskHandle_t task);

#ifdef __cplusplus
}
#endif
