// SPDX-License-Identifier: Apache-2.0
#include <tactility/concurrent/task_suspend.h>
#include <tactility/delay.h>

static_assert(configUSE_MUTEXES == 1);

/** FreeRTOS has no function for this. StaticTask_t has the layout of the task, where uxDummy12 is uxBasePriority and uxMutexesHeld. */
static bool holds_mutex(TaskHandle_t task) {
    const volatile auto* layout = reinterpret_cast<const StaticTask_t*>(task);
    return layout->uxDummy12[1] != 0;
}

extern "C" bool task_suspend_unless_locked(TaskHandle_t task) {
    vTaskSuspend(task);
    // A task on another core runs until that core handles the request
    while (eTaskGetState(task) == eRunning) {
        delay_ticks(1);
    }
    if (holds_mutex(task)) {
        vTaskResume(task);
        return false;
    }
    return true;
}
