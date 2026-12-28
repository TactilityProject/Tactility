// SPDX-License-Identifier: Apache-2.0
#include <tactility/concurrent/thread.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/task_suspend.h>
#include <tactility/OwnedMutex.hpp>
#include <tactility/check.h>
#include <tactility/code_range.h>
#include <tactility/delay.h>
#include <tactility/log.h>
#include <tactility/time.h>

#include <tactility/freertos/task.h>

#include <cstdlib>
#include <cstring>
#include <string>

// Slot 0 is reserved by ESP-IDF's pthread API (see esp_wifi/lwip use of pthread_getspecific).
static const size_t LOCAL_STORAGE_SELF_POINTER_INDEX = 1;
static const char* TAG = "Thread";

struct Thread {
    TaskHandle_t taskHandle = nullptr;
    ThreadState state = THREAD_STATE_STOPPED;
    thread_main_fn_t mainFunction = nullptr;
    void* mainFunctionContext = nullptr;
    int32_t callbackResult = 0;
    thread_state_callback_t stateCallback = nullptr;
    void* stateCallbackContext = nullptr;
    std::string name = "unnamed";
    ThreadPriority priority = THREAD_PRIORITY_NORMAL;
    Mutex mutex = { 0 };
    configSTACK_DEPTH_TYPE stackDepth = 4096;
    bool stackExternal = false;
    // Whether the task was created with xTaskCreatePinnedToCoreWithCaps()
    bool createdWithCaps = false;
    portBASE_TYPE affinity = -1;
    // The next one in `running_threads`, guarded by running_threads_mutex
    Thread* next = nullptr;

    Thread() {
        mutex_construct(&mutex);
    }

    ~Thread() {
        mutex_destruct(&mutex);
    }

    void lock() { mutex_lock(&mutex); }

    void unlock() { mutex_unlock(&mutex); }
};

// The threads between thread_start() and their end, for code_range_end_threads()
static tt::OwnedMutex running_threads_mutex;
static Thread* running_threads = nullptr;

static void remove_running_thread(Thread* thread) {
    mutex_lock(&running_threads_mutex.handle);
    Thread** link = &running_threads;
    while (*link != thread) {
        check(*link != nullptr);
        link = &(*link)->next;
    }
    *link = thread->next;
    mutex_unlock(&running_threads_mutex.handle);
}

static bool is_in_range(const Thread* thread, const CodeRange* range) {
    return code_range_contains(range, reinterpret_cast<const void*>(thread->mainFunction));
}

static bool has_running_thread(const CodeRange* range) {
    mutex_lock(&running_threads_mutex.handle);
    const Thread* thread = running_threads;
    while (thread != nullptr && !is_in_range(thread, range)) {
        thread = thread->next;
    }
    mutex_unlock(&running_threads_mutex.handle);
    return thread != nullptr;
}

static void thread_set_state_internal(Thread* thread, ThreadState newState) {
    thread->lock();
    thread->state = newState;
    auto cb = thread->stateCallback;
    auto cb_ctx = thread->stateCallbackContext;
    thread->unlock();
    if (cb) {
        cb(newState, cb_ctx);
    }
}

static void thread_main_body(void* context) {
    check(context != nullptr);
    auto* thread = static_cast<Thread*>(context);

    // Save Thread instance pointer to task local storage
    check(pvTaskGetThreadLocalStoragePointer(nullptr, LOCAL_STORAGE_SELF_POINTER_INDEX) == nullptr);
    vTaskSetThreadLocalStoragePointer(nullptr, LOCAL_STORAGE_SELF_POINTER_INDEX, thread);

    LOG_I(TAG, "Starting %s", thread->name.c_str()); // No need to lock as we don't allow mutation after thread start
    check(thread->state == THREAD_STATE_STARTING);
    thread_set_state_internal(thread, THREAD_STATE_RUNNING);

    int32_t result = thread->mainFunction(thread->mainFunctionContext);
    thread->lock();
    thread->callbackResult = result;
    thread->unlock();

    check(thread->state == THREAD_STATE_RUNNING);
    thread_set_state_internal(thread, THREAD_STATE_STOPPED);
    LOG_I(TAG, "Stopped %s", thread->name.c_str()); // No need to lock as we don't allow mutation after thread start

    vTaskSetThreadLocalStoragePointer(nullptr, LOCAL_STORAGE_SELF_POINTER_INDEX, nullptr);

    remove_running_thread(thread);

    // The thread can be freed once taskHandle is cleared
    thread->lock();
    const bool createdWithCaps = thread->createdWithCaps;
    thread->taskHandle = nullptr;
    thread->unlock();

#ifdef ESP_PLATFORM
    if (createdWithCaps) {
        vTaskDeleteWithCaps(nullptr);
    }
#endif
    vTaskDelete(nullptr);
}

extern "C" {

Thread* thread_alloc(void) {
    auto* thread = new(std::nothrow) Thread();
    if (thread == nullptr) {
        return nullptr;
    }
    return thread;
}

Thread* thread_alloc_full(
    const char* name,
    size_t stack_size,
    thread_main_fn_t function,
    void* function_context,
    portBASE_TYPE affinity
) {
    auto* thread = new(std::nothrow) Thread();
    if (thread != nullptr) {
        thread_set_name(thread, name);
        thread_set_stack_size(thread, stack_size);
        thread_set_main_function(thread, function, function_context);
        thread_set_affinity(thread, affinity);
    }
    return thread;
}

void thread_free(Thread* thread) {
    check(thread);
    check(thread->state == THREAD_STATE_STOPPED);
    check(thread->taskHandle == nullptr);
    delete thread;
}

void thread_set_name(Thread* thread, const char* name) {
    check(name != nullptr);
    thread->lock();
    check(thread->state == THREAD_STATE_STOPPED);
    thread->name = name;
    thread->unlock();
}

void thread_set_stack_size(Thread* thread, size_t stack_size) {
    thread->lock();
    check(stack_size > 0);
    check(thread->state == THREAD_STATE_STOPPED);

    thread->stackDepth = stack_size / sizeof(StackType_t);
    thread->unlock();
}

void thread_set_stack_external(Thread* thread, bool external) {
    thread->lock();
    check(thread->state == THREAD_STATE_STOPPED);
    thread->stackExternal = external;
    thread->unlock();
}

void thread_set_affinity(Thread* thread, portBASE_TYPE affinity) {
    thread->lock();
    check(thread->state == THREAD_STATE_STOPPED);
    thread->affinity = affinity;
    thread->unlock();
}

void thread_set_main_function(Thread* thread, thread_main_fn_t function, void* context) {
    thread->lock();
    check(function != nullptr);
    check(thread->state == THREAD_STATE_STOPPED);
    thread->mainFunction = function;
    thread->mainFunctionContext = context;
    thread->unlock();
}

void thread_set_priority(Thread* thread, enum ThreadPriority priority) {
    thread->lock();
    check(thread->state == THREAD_STATE_STOPPED);
    thread->priority = priority;
    thread->unlock();
}

void thread_set_state_callback(Thread* thread, thread_state_callback_t callback, void* context) {
    thread->lock();
    check(callback != nullptr);
    check(thread->state == THREAD_STATE_STOPPED);
    thread->stateCallback = callback;
    thread->stateCallbackContext = context;
    thread->unlock();
}

ThreadState thread_get_state(Thread* thread) {
    check(xPortInIsrContext() == pdFALSE);
    thread->lock();
    ThreadState state = thread->state;
    thread->unlock();
    return state;
}

error_t thread_start(Thread* thread) {
    thread->lock();
    check(thread->mainFunction != nullptr);
    check(thread->state == THREAD_STATE_STOPPED);
    check(thread->stackDepth);
    thread->unlock();

    thread_set_state_internal(thread, THREAD_STATE_STARTING);

    thread->lock();
    auto priority = static_cast<UBaseType_t>(thread->priority);
    portBASE_TYPE affinity = thread->affinity;
    bool stackExternal = thread->stackExternal;
    thread->createdWithCaps = false;
    thread->unlock();

    // Held until taskHandle is set, as code_range_end_threads() deletes the task of every thread in the list.
    // The new task takes it before it ends.
    mutex_lock(&running_threads_mutex.handle);
    BaseType_t result = pdFAIL;
#ifdef ESP_PLATFORM
    if (stackExternal) {
        // Set before the task can read it, as the task can run before the creation call returns
        thread->createdWithCaps = true;
        result = xTaskCreatePinnedToCoreWithCaps(
            thread_main_body,
            thread->name.c_str(),
            thread->stackDepth,
            thread,
            priority,
            &thread->taskHandle,
            affinity != -1 ? affinity : tskNO_AFFINITY,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
        if (result != pdPASS) {
            thread->createdWithCaps = false;
        }
    }
#endif
    if (result == pdPASS) {
        // Stack is in external memory
    } else if (affinity != -1) {
#ifdef ESP_PLATFORM
        result = xTaskCreatePinnedToCore(
            thread_main_body,
            thread->name.c_str(),
            thread->stackDepth,
            thread,
            priority,
            &thread->taskHandle,
            affinity
        );
#else
        result = xTaskCreate(
            thread_main_body,
            thread->name.c_str(),
            thread->stackDepth,
            thread,
            priority,
            &thread->taskHandle
        );
#endif
    } else {
        result = xTaskCreate(
            thread_main_body,
            thread->name.c_str(),
            thread->stackDepth,
            thread,
            priority,
            &thread->taskHandle
        );
    }

    if (result == pdPASS) {
        thread->next = running_threads;
        running_threads = thread;
    }
    mutex_unlock(&running_threads_mutex.handle);

    if (result != pdPASS) {
        thread_set_state_internal(thread, THREAD_STATE_STOPPED);
        thread->lock();
        thread->taskHandle = nullptr;
        thread->unlock();
        return ERROR_UNDEFINED;
    }

    return ERROR_NONE;
}

error_t thread_join(Thread* thread, TickType_t timeout, TickType_t poll_interval) {
    check(thread_get_current() != thread);

    TickType_t start_ticks = get_ticks();
    while (thread_get_task_handle(thread)) {
        delay_ticks(poll_interval);
        if (get_ticks() - start_ticks > timeout) {
            return ERROR_TIMEOUT;
        }
    }

    return ERROR_NONE;
}

TaskHandle_t thread_get_task_handle(Thread* thread) {
    thread->lock();
    auto* handle = thread->taskHandle;
    thread->unlock();
    return handle;
}

int32_t thread_get_return_code(Thread* thread) {
    thread->lock();
    check(thread->state == THREAD_STATE_STOPPED);
    auto result = thread->callbackResult;
    thread->unlock();
    return result;
}

uint32_t thread_get_stack_space(Thread* thread) {
    if (xPortInIsrContext() == pdTRUE) {
        return 0;
    }
    thread->lock();
    check(thread->state == THREAD_STATE_RUNNING);
    auto result = uxTaskGetStackHighWaterMark(thread->taskHandle) * sizeof(StackType_t);
    thread->unlock();
    return result;
}

/**
 * @param[in] force also deletes the threads that hold a mutex
 * @param[out] out_remaining whether threads remain because they hold a mutex
 * @return the number of threads that were deleted
 */
static size_t delete_running_threads(const CodeRange* range, bool force, bool& out_remaining) {
    out_remaining = false;
    size_t count = 0;
    mutex_lock(&running_threads_mutex.handle);
    Thread** link = &running_threads;
    while (*link != nullptr) {
        Thread* thread = *link;
        if (!is_in_range(thread, range)) {
            link = &thread->next;
            continue;
        }
        // With both locks held, so the thread doesn't end meanwhile
        thread->lock();
        if (!task_suspend_unless_locked(thread->taskHandle) && !force) {
            thread->unlock();
            out_remaining = true;
            link = &thread->next;
            continue;
        }
        *link = thread->next;
#ifdef ESP_PLATFORM
        if (thread->createdWithCaps) {
            vTaskDeleteWithCaps(thread->taskHandle);
        } else
#endif
        {
            vTaskDelete(thread->taskHandle);
        }
        thread->taskHandle = nullptr;
        thread->state = THREAD_STATE_STOPPED;
        thread->unlock();
        count++;
    }
    mutex_unlock(&running_threads_mutex.handle);
    return count;
}

size_t code_range_end_threads(const CodeRange* range, uint32_t grace_ms) {
    const TickType_t start_ticks = get_ticks();
    while (has_running_thread(range) && get_ticks() - start_ticks < millis_to_ticks(grace_ms)) {
        delay_millis(10);
    }

    const TickType_t delete_start = get_ticks();
    bool remaining = false;
    size_t count = delete_running_threads(range, false, remaining);
    while (remaining) {
        // Without the locks, as the thread can need them before it releases its own
        delay_ticks(1);
        const bool force = get_ticks() - delete_start >= millis_to_ticks(TASK_MUTEX_WAIT_MS);
        count += delete_running_threads(range, force, remaining);
    }
    return count;
}

Thread* thread_get_current(void) {
    check(xPortInIsrContext() == pdFALSE);
    return (Thread*)pvTaskGetThreadLocalStoragePointer(nullptr, LOCAL_STORAGE_SELF_POINTER_INDEX);
}

}
