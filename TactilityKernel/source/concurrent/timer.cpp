// SPDX-License-Identifier: Apache-2.0
#include <tactility/concurrent/timer.h>
#include <tactility/OwnedMutex.hpp>
#include <tactility/check.h>
#include <tactility/code_range_internal.h>
#include <tactility/delay.h>
#include <tactility/freertos/timers.h>

#include <atomic>
#include <new>

struct Timer {
    TimerHandle_t handle = nullptr;
    timer_callback_t callback;
    void* context;
    // Set when the callback must not be called anymore
    std::atomic<bool> ended { false };
    // Set by the timer task before it reads `ended`, so ending the timer either prevents the callback or sees that it runs
    std::atomic<bool> running { false };
    // See code_range_disarm(). Guarded by timers_mutex, like `next`.
    uint32_t disarmed_by = 0;
    Timer* next = nullptr;
    // Whether the timer task got the command that deletes `handle`
    bool handle_deleted = false;
};

namespace {

tt::OwnedMutex timers_mutex;
Timer* timers = nullptr;
// Freed by a callback while the queue of the timer task was full. Guarded by timers_mutex.
Timer* undeleted_timers = nullptr;

bool is_timer_task() {
    return xTaskGetCurrentTaskHandle() == xTimerGetTimerDaemonTaskHandle();
}

void timer_callback_internal(TimerHandle_t handle) {
    auto* timer = static_cast<Timer*>(pvTimerGetTimerID(handle));
    timer->running = true;
    if (!timer->ended) {
        timer->callback(timer->context);
    }
    timer->running = false;
}

/** Makes sure that the callback isn't running and doesn't run anymore. A callback can end its own timer. */
void end_callback(Timer* timer) {
    timer->ended = true;
    if (is_timer_task()) {
        return;
    }
    while (timer->running) {
        delay_ticks(1);
    }
}

void delete_timer(void* context, uint32_t) {
    delete static_cast<Timer*>(context);
}

/** @return false when the queue of the timer task stayed full */
bool try_delete(Timer* timer, TickType_t timeout) {
    if (!timer->handle_deleted && xTimerDelete(timer->handle, timeout) != pdPASS) {
        return false;
    }
    timer->handle_deleted = true;
    // The timer task uses the memory until it has handled the deletion, so it frees it after that
    return xTimerPendFunctionCall(delete_timer, timer, 0, timeout) == pdPASS;
}

/** Never waits, as the caller can hold a lock that a callback needs */
void delete_undeleted_timers() {
    mutex_lock(&timers_mutex.handle);
    while (undeleted_timers != nullptr) {
        Timer* timer = undeleted_timers;
        Timer* next = timer->next;
        if (!try_delete(timer, 0)) {
            break;
        }
        undeleted_timers = next;
    }
    mutex_unlock(&timers_mutex.handle);
}

/** Frees a timer that isn't in the list anymore */
void destroy(Timer* timer) {
    end_callback(timer);
    // The timer task can't wait for space in its own queue
    if (!try_delete(timer, is_timer_task() ? 0 : portMAX_DELAY)) {
        mutex_lock(&timers_mutex.handle);
        timer->next = undeleted_timers;
        undeleted_timers = timer;
        mutex_unlock(&timers_mutex.handle);
    }
}

/** Requires timers_mutex */
void unlink(Timer* timer) {
    Timer** link = &timers;
    while (*link != timer) {
        check(*link != nullptr);
        link = &(*link)->next;
    }
    *link = timer->next;
}

} // namespace

size_t timer_disarm_range(const CodeRange* range, uint32_t owner) {
    size_t count = 0;
    while (true) {
        mutex_lock(&timers_mutex.handle);
        Timer* timer = timers;
        while (timer != nullptr && (timer->disarmed_by != 0 || !code_range_contains(range, reinterpret_cast<const void*>(timer->callback)))) {
            timer = timer->next;
        }
        if (timer != nullptr) {
            timer->disarmed_by = owner;
        }
        mutex_unlock(&timers_mutex.handle);
        if (timer == nullptr) {
            return count;
        }
        end_callback(timer);
        xTimerStop(timer->handle, portMAX_DELAY);
        count++;
    }
}

void timer_release_disarmed(uint32_t owner) {
    while (true) {
        mutex_lock(&timers_mutex.handle);
        Timer* timer = timers;
        while (timer != nullptr && timer->disarmed_by != owner) {
            timer = timer->next;
        }
        if (timer != nullptr) {
            unlink(timer);
        }
        mutex_unlock(&timers_mutex.handle);
        if (timer == nullptr) {
            return;
        }
        destroy(timer);
    }
}

extern "C" {

struct Timer* timer_alloc(enum TimerType type, TickType_t ticks, timer_callback_t callback, void* context) {
    check(xPortInIsrContext() == pdFALSE);
    check(callback != NULL);
    delete_undeleted_timers();

    auto* timer = new (std::nothrow) Timer { .callback = callback, .context = context };
    if (timer == nullptr) {
        return nullptr;
    }

    BaseType_t auto_reload = (type == TIMER_TYPE_ONCE) ? pdFALSE : pdTRUE;
    timer->handle = xTimerCreate(NULL, ticks, auto_reload, timer, timer_callback_internal);

    if (timer->handle == nullptr) {
        delete timer;
        return nullptr;
    }

    mutex_lock(&timers_mutex.handle);
    timer->next = timers;
    timers = timer;
    mutex_unlock(&timers_mutex.handle);
    return timer;
}

void timer_free(struct Timer* timer) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    mutex_lock(&timers_mutex.handle);
    const bool disarmed = timer->disarmed_by != 0;
    if (!disarmed) {
        unlink(timer);
    }
    mutex_unlock(&timers_mutex.handle);
    if (disarmed) {
        // code_range_release() frees it
        end_callback(timer);
    } else {
        destroy(timer);
    }
}

error_t timer_start(struct Timer* timer) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    return (xTimerStart(timer->handle, portMAX_DELAY) == pdPASS) ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t timer_stop(struct Timer* timer) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    return (xTimerStop(timer->handle, portMAX_DELAY) == pdPASS) ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t timer_reset_with_interval(struct Timer* timer, TickType_t interval) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    if (xTimerChangePeriod(timer->handle, interval, portMAX_DELAY) != pdPASS) {
        return ERROR_TIMEOUT;
    }
    return (xTimerReset(timer->handle, portMAX_DELAY) == pdPASS) ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t timer_set_interval_from_callback(struct Timer* timer, TickType_t interval) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    return (xTimerChangePeriod(timer->handle, interval, 0) == pdPASS) ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t timer_reset(struct Timer* timer) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    return (xTimerReset(timer->handle, portMAX_DELAY) == pdPASS) ? ERROR_NONE : ERROR_TIMEOUT;
}

bool timer_is_running(struct Timer* timer) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    return xTimerIsTimerActive(timer->handle) != pdFALSE;
}

TickType_t timer_get_expiry_time(struct Timer* timer) {
    check(xPortInIsrContext() == pdFALSE);
    check(timer != NULL);
    return xTimerGetExpiryTime(timer->handle);
}

error_t timer_set_pending_callback(struct Timer* timer, timer_pending_callback_t callback, void* context, uint32_t arg, TickType_t timeout) {
    (void)timer; // Unused in this implementation but kept for API consistency if needed later
    BaseType_t result;
    if (xPortInIsrContext() == pdTRUE) {
        check(timeout == 0);
        result = xTimerPendFunctionCallFromISR(callback, context, arg, NULL);
    } else {
        result = xTimerPendFunctionCall(callback, context, arg, timeout);
    }
    return (result == pdPASS) ? ERROR_NONE : ERROR_TIMEOUT;
}

void timer_set_callback_priority(struct Timer* timer, enum ThreadPriority priority) {
    (void)timer; // Unused in this implementation but kept for API consistency if needed later
    check(xPortInIsrContext() == pdFALSE);

    TaskHandle_t task_handle = xTimerGetTimerDaemonTaskHandle();
    check(task_handle != NULL);

    vTaskPrioritySet(task_handle, (UBaseType_t)priority);
}

} // extern "C"
