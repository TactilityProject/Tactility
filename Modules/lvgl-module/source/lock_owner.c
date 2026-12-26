// SPDX-License-Identifier: Apache-2.0
#include "lock_owner.h"

#include <lvgl/lvgl.h>

#include <tactility/freertos/task.h>

#include <stdatomic.h>

/** Only changed by the task that holds the lock. Other tasks only compare it with themselves. */
static _Atomic(TaskHandle_t) owner = NULL;
/** Guarded by the lock */
static uint32_t depth = 0;

void lvgl_lock_taken(void) {
    if (depth++ == 0) {
        atomic_store(&owner, xTaskGetCurrentTaskHandle());
    }
}

void lvgl_lock_releasing(void) {
    if (--depth == 0) {
        atomic_store(&owner, NULL);
    }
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
