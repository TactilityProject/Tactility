// SPDX-License-Identifier: Apache-2.0
#include "lock_private.h"

#include <lvgl/lvgl.h>

#include <tactility/concurrent/recursive_mutex.h>
#include <tactility/freertos/task.h>

#include <stdatomic.h>

/** Exists as long as the firmware runs, so a task can wait for it while LVGL stops or starts */
static struct RecursiveMutex mutex;
/** Guarded by the mutex */
static bool running = false;
/** Only changed by the task that holds the mutex. Other tasks only compare it with themselves. */
static _Atomic(TaskHandle_t) owner = NULL;
/** Guarded by the mutex */
static uint32_t depth = 0;

__attribute__((constructor)) static void construct_mutex(void) {
    recursive_mutex_construct(&mutex);
}

static void on_taken(void) {
    if (depth++ == 0) {
        atomic_store(&owner, xTaskGetCurrentTaskHandle());
    }
}

void lvgl_lock_set_running(bool is_running) {
    running = is_running;
}

void lvgl_lock(void) {
    recursive_mutex_lock(&mutex);
    on_taken();
}

bool lvgl_try_lock(uint32_t timeout) {
    if (!recursive_mutex_try_lock(&mutex, timeout)) {
        return false;
    }
    if (!running) {
        recursive_mutex_unlock(&mutex);
        return false;
    }
    on_taken();
    return true;
}

void lvgl_unlock(void) {
    if (--depth == 0) {
        atomic_store(&owner, NULL);
    }
    recursive_mutex_unlock(&mutex);
}

bool lvgl_unlock_all(void) {
    if (atomic_load(&owner) != xTaskGetCurrentTaskHandle()) {
        return false;
    }
    for (uint32_t remaining = depth; remaining > 0; remaining--) {
        lvgl_unlock();
    }
    return true;
}

void lvgl_run_on_task(void (*function)(void*), void* argument) {
    lvgl_lock();
    function(argument);
    lvgl_unlock();
}
