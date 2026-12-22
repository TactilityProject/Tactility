// SPDX-License-Identifier: Apache-2.0
#include <tactility/kernel_worker.h>

#include <tactility/concurrent/dispatcher.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/log.h>

#include <atomic>

#define TAG "kernel_worker"

namespace {

// The same as the timer task, which runs the device transitions of hotplug now
constexpr size_t STACK_SIZE = 5120;

struct Worker {
    Mutex mutex {};
    DispatcherHandle_t dispatcher = nullptr;
    Thread* thread = nullptr;
    std::atomic<TaskHandle_t> task { nullptr };

    Worker() { mutex_construct(&mutex); }
};

Worker& worker() {
    static Worker instance;
    return instance;
}

int32_t worker_main(void* context) {
    auto* state = static_cast<Worker*>(context);
    state->task = xTaskGetCurrentTaskHandle();
    while (dispatcher_consume(state->dispatcher) != ERROR_INVALID_STATE) {
    }
    return 0;
}

/** Requires the mutex of the worker */
error_t start_locked(Worker& state) {
    state.dispatcher = dispatcher_alloc();
    if (state.dispatcher == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    state.thread = thread_alloc_full("kernel_worker", STACK_SIZE, worker_main, &state, -1);
    if (state.thread == nullptr) {
        dispatcher_free(state.dispatcher);
        state.dispatcher = nullptr;
        return ERROR_OUT_OF_MEMORY;
    }
    thread_set_stack_external(state.thread, true);
    if (thread_start(state.thread) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start");
        thread_free(state.thread);
        state.thread = nullptr;
        dispatcher_free(state.dispatcher);
        state.dispatcher = nullptr;
        return ERROR_OUT_OF_MEMORY;
    }
    return ERROR_NONE;
}

} // namespace

extern "C" {

error_t kernel_worker_queue(kernel_worker_fn_t work, void* context) {
    auto& state = worker();
    mutex_lock(&state.mutex);
    if (state.thread == nullptr) {
        const error_t error = start_locked(state);
        if (error != ERROR_NONE) {
            mutex_unlock(&state.mutex);
            return error;
        }
    }
    const error_t error = dispatcher_dispatch(state.dispatcher, context, work);
    mutex_unlock(&state.mutex);
    return error;
}

bool kernel_worker_is_current(void) {
    const TaskHandle_t current = xTaskGetCurrentTaskHandle();
    return current != nullptr && worker().task.load() == current;
}

} // extern "C"
