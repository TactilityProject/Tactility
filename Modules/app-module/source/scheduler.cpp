// SPDX-License-Identifier: Apache-2.0
#include <app/instance.h>
#include <app/loader.h>
#include <app/memory.h>
#include <app/private/arguments.h>
#include <app/private/event.h>
#include <app/private/fd_table.h>
#include <app/private/ledger.h>
#include <app/private/resources.h>
#include <app/private/scheduler.h>
#include <app/private/stream_internal.h>
#include <app/scheduler.h>
#include <app/io.h>
#include <app/signal.h>
#include <app/stream.h>

#include <service/instance.h>
#include <service/manager.h>

#include <tactility/error.h>
#include <tactility/check.h>
#include <tactility/code_range.h>
#include <tactility/log.h>
#include <tactility/delay.h>
#include <tactility/memory.h>
#include <tactility/time.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <ranges>
#include <string>
#include <unistd.h>
#include <vector>

constexpr auto* TAG = "app_scheduler";

// The app instance whose task this thread is, so code running on an app's own task can retrieve it via
// app_scheduler_current_app_id() without it being threaded through as a parameter.
#ifdef ESP_PLATFORM
// A FreeRTOS task-local slot rather than thread_local, which faults before the scheduler starts
// (e.g. a write() during early boot). Slot 0 is reserved by ESP-IDF's pthread API.
constexpr size_t APP_INSTANCE_ID_THREAD_SLOT_INDEX = 1;

AppInstanceId get_current_app_id() {
    // No current task before the scheduler starts (e.g. newlib's stdio setup calling fstat()),
    // where pvTaskGetThreadLocalStoragePointer(nullptr, ...) would dereference a null task.
    if (xTaskGetCurrentTaskHandle() == nullptr) {
        return 0;
    }
    return reinterpret_cast<uintptr_t>(pvTaskGetThreadLocalStoragePointer(nullptr, APP_INSTANCE_ID_THREAD_SLOT_INDEX));
}

void set_current_app_id(AppInstanceId app_instance_id) {
    vTaskSetThreadLocalStoragePointer(nullptr, APP_INSTANCE_ID_THREAD_SLOT_INDEX, reinterpret_cast<void*>(static_cast<uintptr_t>(app_instance_id)));
}
#else
// thread_local rather than a FreeRTOS task-local slot: on the simulator, that slot is read from whichever
// task is scheduled, even by a foreign thread (e.g. SDL's), which must never be mistaken for an app.
thread_local AppInstanceId current_app_id = 0;

AppInstanceId get_current_app_id() {
    return current_app_id;
}

void set_current_app_id(AppInstanceId app_instance_id) {
    current_app_id = app_instance_id;
}
#endif

// Matches TactilityKernel's Thread wrapper's THREAD_PRIORITY_NORMAL.
constexpr UBaseType_t APP_TASK_PRIORITY = 4;

// Used when an app's manifest doesn't request a specific stack depth (0). 8192 bytes' worth.
constexpr size_t APP_DEFAULT_STACK_DEPTH = 8192 / sizeof(StackType_t);

// Task control blocks must stay in internal RAM; only the stack itself may live in external memory.
constexpr MemoryPolicy APP_TASK_TCB_POLICY = { MEMORY_CAPABILITY_INTERNAL, 0, 0 };

constexpr auto* APP_REAPER_TASK_NAME = "app_reaper";
constexpr size_t APP_REAPER_STACK_DEPTH = 2048 / sizeof(StackType_t);

namespace {

struct TaskContext {
    /** The id of the app's manifest, empty without one */
    AppId app_id;
    const AppLoaderApi* loader;
    void* runtime;
    AppInstanceId app_instance_id;
    /** Nullable, null-terminated. */
    char** argv;
    StackType_t* stackBuffer;
    StaticTask_t* taskTcb;
    // Live allocations of the app's own code, see app/memory.h. Only updated by the app's own task.
    int32_t allocCount;
    int64_t allocBytes;
    // APP_MANIFEST_FLAG_CLEANUP: the instance's memory and files are released too (see app/private/resources.h)
    bool cleanup;
#ifdef ESP_PLATFORM
    // The app's own stdin, nullptr when it uses the shared one
    FILE* stdinStream = nullptr;
    FILE* sharedStdin = nullptr;
#endif
};

struct ReaperContext {
    TaskHandle_t target;
    StackType_t* stackBuffer;
    StaticTask_t* taskTcb;
};

void reaper_task_main(void* context) {
    auto* ctx = static_cast<ReaperContext*>(context);

    while (eTaskGetState(ctx->target) == eRunning) {
        taskYIELD();
    }
    vTaskDelete(ctx->target);
    memory_free(ctx->stackBuffer);
    memory_free(ctx->taskTcb);
    delete ctx;

    vTaskDelete(nullptr);
}

// Hands off this task's own statically-allocated stack/TCB (which it can never safely free
// itself - a task can't free the stack it's still running on) to a short-lived helper task, then suspends forever. Never returns.
void reap_self(StackType_t* stack_buffer, StaticTask_t* task_tcb) {
    auto* reaper_ctx = new (std::nothrow) ReaperContext { xTaskGetCurrentTaskHandle(), stack_buffer, task_tcb };
    if (reaper_ctx == nullptr || xTaskCreate(reaper_task_main, APP_REAPER_TASK_NAME, APP_REAPER_STACK_DEPTH, reaper_ctx, tskIDLE_PRIORITY, nullptr) != pdPASS) {
        LOG_E(TAG, "Failed to create app reaper task; leaking stack buffer");
        delete reaper_ctx;
    }
    vTaskSuspend(nullptr);
}

void set_state(AppInstanceId app_instance_id, AppInstanceState state) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    if (iterator != ledger.instances.end()) {
        iterator->second.state = state;
    }
    mutex_unlock(&ledger.mutex);
}

void set_code(AppInstanceId app_instance_id, const CodeRange& code) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    ledger.instances.find(app_instance_id)->second.code = code;
    mutex_unlock(&ledger.mutex);
}

/** Marks the instance as active, unless it was told to stop while it was starting. */
void set_active(AppInstanceId app_instance_id) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    if (iterator != ledger.instances.end() && iterator->second.state == APP_INSTANCE_STATE_STARTING) {
        iterator->second.state = APP_INSTANCE_STATE_ACTIVE;
    }
    mutex_unlock(&ledger.mutex);
}

bool is_stopping(AppInstanceId app_instance_id) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    const bool stopping = iterator != ledger.instances.end() && iterator->second.state == APP_INSTANCE_STATE_STOPPING;
    mutex_unlock(&ledger.mutex);
    return stopping;
}

// Set while this thread is an app instance's task running AppLoaderApi::run().
thread_local TaskContext* current_task_context = nullptr;

// Number of app_scheduler_block_exit() calls of this task
thread_local uint32_t exit_block_depth = 0;

std::atomic<AppInstanceListener> listeners[APP_INSTANCE_LISTENER_LIMIT] {};

void call_listeners(AppInstanceId app_instance_id, const char* app_id, const CodeRange& code, AppInstancePhase phase) {
    const AppInstanceInfo info { app_instance_id, app_id, code };
    // Their own calls, and those of other apps that they call, aren't those of this app
    const AppTrackingPause pause;
    app_scheduler_block_exit();
    for (const auto& listener : listeners) {
        if (const AppInstanceListener function = listener.load(); function != nullptr) {
            function(&info, phase);
        }
    }
    app_scheduler_allow_exit();
}

// Not the kernel's Mutex, as a task that is unwinding on the simulator isn't a FreeRTOS task anymore
std::mutex shared_unloads_mutex;
/** The start of the code of every instance that ended while another one used the same code, and that didn't unload it yet */
std::vector<uintptr_t> shared_unloads;

bool has_shared_unload(uintptr_t code_start) {
    std::lock_guard lock(shared_unloads_mutex);
    return std::ranges::find(shared_unloads, code_start) != shared_unloads.end();
}

/** @param[in] code_start does nothing when it is 0 */
void finish_shared_unload(uintptr_t code_start) {
    std::lock_guard lock(shared_unloads_mutex);
    if (const auto iterator = std::ranges::find(shared_unloads, code_start); iterator != shared_unloads.end()) {
        shared_unloads.erase(iterator);
    }
}

/**
 * Marks the instance as ending.
 * @param[out] shared_code the start of the code when another instance uses the same code, for finish_shared_unload(), otherwise 0
 * @return the code that is unloaded with it, which is empty when it is shared
 */
CodeRange begin_ending(AppInstanceId app_instance_id, uintptr_t& shared_code) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto& record = ledger.instances.find(app_instance_id)->second;
    record.ending = true;
    CodeRange code = record.code;
    record.code = {};
    shared_code = 0;
    for (const auto& other : ledger.instances | std::views::values) {
        if (other.code.end != 0 && other.code.start == code.start) {
            shared_code = code.start;
            code = {};
            {
                std::lock_guard lock(shared_unloads_mutex);
                shared_unloads.push_back(shared_code);
            }
            break;
        }
    }
    mutex_unlock(&ledger.mutex);
    return code;
}

/** Closes every fd without the ledger lock, as the operations of a file can be code of the app */
void close_fds(AppInstanceId app_instance_id) {
    AppFile files[APP_MAX_FDS];
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    const int count = app_fd_table_take_all(&ledger.instances.find(app_instance_id)->second.fd_table, files);
    mutex_unlock(&ledger.mutex);
    for (int i = 0; i < count; i++) {
        files[i].ops->close(files[i].object);
        if (files[i].ops->release != nullptr) {
            files[i].ops->release(files[i].object);
        }
    }
}

/** Stops the timers and subscriptions of the code. @return how many there were */
CodeRangeLeftovers disarm_code(const CodeRange& code, AppInstanceId app_instance_id) {
    return code.end != 0 ? code_range_disarm(&code, app_instance_id) : CodeRangeLeftovers {};
}

/** Frees what was kept while the code was unloaded, because its static destructors can use it */
void release_unloaded(AppInstanceId app_instance_id, const char* app_id) {
    code_range_release(app_instance_id);
    app_resources_release(app_instance_id);
    call_listeners(app_instance_id, app_id, {}, APP_INSTANCE_PHASE_UNLOADED);
}

#ifndef ESP_PLATFORM
// On the simulator, a task ending itself unwinds its whole stack (pthread_exit()). After exit(), that
// stack still holds the app's own frames, so its binary may only be unloaded once the unwind has
// passed them: this guard lives in app_task_main()'s frame and unloads when the unwind destroys it.
struct DeferredUnload {
    const AppLoaderApi* loader = nullptr;
    void* runtime = nullptr;
    uintptr_t shared_code = 0;
    AppInstanceId app_instance_id = 0;
    AppId app_id = {};

    struct Unloaded {
        AppInstanceId app_instance_id;
        std::string app_id;
    };

    ~DeferredUnload() {
        if (loader != nullptr) {
            loader->unload(runtime);
            finish_shared_unload(shared_code);
            {
                std::lock_guard lock(unloaded_mutex);
                unloaded.push_back({ app_instance_id, app_id });
            }
            pending.fetch_sub(1, std::memory_order_release);
        }
    }

    // A binary that is still loaded would be reused by the next load of the same path, globals included
    static inline std::atomic<int> pending { 0 };
    // Waiting for release_unloaded(), which can't run in the destructor as that isn't a task anymore
    static inline std::mutex unloaded_mutex;
    static inline std::vector<Unloaded> unloaded;
};

thread_local DeferredUnload* current_deferred_unload = nullptr;

constexpr TickType_t DEFERRED_UNLOAD_WAIT_TICKS = pdMS_TO_TICKS(1000);

void finish_deferred_unloads() {
    const TickType_t start = get_ticks();
    while (DeferredUnload::pending.load(std::memory_order_acquire) > 0
        && get_timeout_remaining_ticks(DEFERRED_UNLOAD_WAIT_TICKS, start) > 0) {
        delay_ticks(1);
    }
    std::vector<DeferredUnload::Unloaded> unloaded;
    {
        std::lock_guard lock(DeferredUnload::unloaded_mutex);
        unloaded.swap(DeferredUnload::unloaded);
    }
    for (const auto& instance : unloaded) {
        release_unloaded(instance.app_instance_id, instance.app_id.c_str());
    }
}
#endif

void set_task(AppInstanceId app_instance_id, TaskHandle_t task) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    if (iterator != ledger.instances.end()) {
        iterator->second.task = task;
        // Streams bound before this instance's task existed (app_start_with_streams())
        // only got producer_task filled in as NULL at subscribe time. Backfill it now.
        AppFdTable& fd_table = iterator->second.fd_table;
        for (auto& slot : fd_table.slots) {
            if (slot.in_use && slot.file.ops == app_stream_ops()) {
                static_cast<AppStream*>(slot.file.object)->producer_task = task;
            }
        }
    }
    mutex_unlock(&ledger.mutex);
}

// Takes a reference on app_instance_id's completion signal (see AppCompletionSignal), for the caller to wait on.
// Returns nullptr when the instance ended already.
AppCompletionSignal* acquire_completion_signal(AppInstanceId app_instance_id) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    AppCompletionSignal* completion = nullptr;
    if (iterator != ledger.instances.end()) {
        completion = iterator->second.completion;
        completion->refcount++;
    }
    mutex_unlock(&ledger.mutex);
    return completion;
}

// Releases a reference taken by acquire_completion_signal(), deleting the signal (and its
// semaphore) if this was the last one.
void release_completion_signal(AppCompletionSignal* completion) {
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    bool should_delete = (--completion->refcount == 0);
    mutex_unlock(&ledger.mutex);
    if (should_delete) {
        vSemaphoreDelete(completion->semaphore);
        delete completion;
    }
}

const char* loader_service_id_for(AppLocationType type) {
    return (type == APP_LOCATION_MEMORY) ? APP_LOADER_MEMORY_SERVICE_ID : APP_LOADER_PATH_SERVICE_ID;
}

const AppLoaderApi* find_loader_api(AppLocationType type) {
    ServiceInstance* instance = service_manager_find_instance(loader_service_id_for(type));
    if (instance == nullptr) {
        return nullptr;
    }
    return static_cast<const AppLoaderApi*>(service_instance_get_data(instance));
}

// If this instance was launched via app_start_for_result(), delivers @a result (its
// own AppMainFn/AppLoaderApi::run() return value) to its parent. No-op for a top-level instance
// (parent_id == 0).
void deliver_result_to_parent_if_any(AppInstanceId app_instance_id, int32_t result) {
    auto& ledger = app_ledger();

    AppInstanceId parent_id;
    AppEvent event { .type = APP_EVENT_RESULT, .timestamp = 0, .result = {} };

    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    if (iterator == ledger.instances.end()) {
        mutex_unlock(&ledger.mutex);
        return;
    }
    parent_id = iterator->second.parent_id;
    event.result.launch_id = app_instance_id;
    event.result.result = result;
    mutex_unlock(&ledger.mutex);

    if (parent_id != 0) {
        app_event_emit(parent_id, &event);
    }
}

void finish_app_task(TaskContext* ctx, int32_t result, bool exiting);

void app_task_main(void* context) {
    auto* ctx = static_cast<TaskContext*>(context);
#ifndef ESP_PLATFORM
    DeferredUnload deferred_unload;
    current_deferred_unload = &deferred_unload;
#endif

    check(get_current_app_id() == 0);
    set_current_app_id(ctx->app_instance_id);

    // Debug logging so it's invisible by default
    // When logging happens, it can distort the application stdout, which breaks apps that use
    // stdout to output important information, such as the file selection dialog app.
    LOG_I(TAG, "[instance %lu] Task started", ctx->app_instance_id);

    set_active(ctx->app_instance_id);

    call_listeners(ctx->app_instance_id, ctx->app_id, {}, APP_INSTANCE_PHASE_STARTING);

    // Apps can share these files (e.g. esp-idf with newlib), where printf() prints nothing after a failed write
    clearerr(stdout);
    clearerr(stderr);

#ifdef ESP_PLATFORM
    // The tasks of esp-idf share one stdin, including its buffer, lock and end-of-file flag
    ctx->sharedStdin = stdin;
    ctx->stdinStream = fdopen(STDIN_FILENO, "r");
    if (ctx->stdinStream != nullptr) {
        stdin = ctx->stdinStream;
    }
#endif

    current_task_context = ctx;
    int32_t result = ctx->loader->run(ctx->runtime, ctx->app_instance_id, app_arguments_count_null_terminated(ctx->argv), ctx->argv);
    current_task_context = nullptr;

    finish_app_task(ctx, result, false);
}

// Everything after an app's AppLoaderApi::run() returned, or after it called exit(). Ends the calling task.
void finish_app_task(TaskContext* ctx, int32_t result, bool exiting) {
    // The platform might buffer stdout (e.g. esp-idf with newlib)
    // Do a manual flush to ensure data has been written:
    fflush(stdout);

#ifdef ESP_PLATFORM
    if (ctx->stdinStream != nullptr) {
        stdin = ctx->sharedStdin;
        // With ungetc(), the rest of the buffer is counted in _ur
        const int unused = ctx->stdinStream->_r + (ctx->stdinStream->_ub._base != nullptr ? ctx->stdinStream->_ur : 0);
        if (unused > 0) {
            app_io_set_unused_input(static_cast<size_t>(unused));
        }
        // The fd table closes the fd
        ctx->stdinStream->_close = nullptr;
        fclose(ctx->stdinStream);
    }
#endif

    uintptr_t shared_code = 0;
    const CodeRange code = begin_ending(ctx->app_instance_id, shared_code);
    // First, as the subscriptions and their event group can be on the part of the stack that the app returned from
    const size_t event_subscriptions = app_event_remove_all(ctx->app_instance_id);
    if (code.end != 0) {
        code_range_detach_event_groups(&code);
    }
    set_current_app_id(0);
    call_listeners(ctx->app_instance_id, ctx->app_id, code, APP_INSTANCE_PHASE_ENDING);

    // The app's own tasks run its code and use its windows and timers. The kernel's threads can end tasks and the other way around.
    const TickType_t end_start = get_ticks();
    size_t threads = code.end != 0 ? code_range_end_threads(&code, APP_CLEANUP_TASK_GRACE_MS) : 0;
    const uint32_t waited_ms = pdTICKS_TO_MS(get_ticks() - end_start);
    app_resources_release_tasks(ctx->app_instance_id, waited_ms < APP_CLEANUP_TASK_GRACE_MS ? APP_CLEANUP_TASK_GRACE_MS - waited_ms : 0);
    threads += code.end != 0 ? code_range_end_threads(&code, 0) : 0;

    // Before the windows, because the callbacks can use their widgets
    app_resources_stop_timers(ctx->app_instance_id);
    CodeRangeLeftovers leftovers = disarm_code(code, ctx->app_instance_id);
    call_listeners(ctx->app_instance_id, ctx->app_id, code, APP_INSTANCE_PHASE_ENDED);
    // The callbacks of the windows could still register new ones
    app_resources_stop_timers(ctx->app_instance_id);
    const CodeRangeLeftovers late_leftovers = disarm_code(code, ctx->app_instance_id);
    leftovers.timers += late_leftovers.timers;
    leftovers.subscriptions += late_leftovers.subscriptions + event_subscriptions;
    if (threads != 0 || leftovers.timers != 0 || leftovers.subscriptions != 0) {
        LOG_W(TAG, "[instance %lu] Removed %u threads, %u timers and %u event subscriptions that %s left behind", ctx->app_instance_id,
            static_cast<unsigned>(threads), static_cast<unsigned>(leftovers.timers), static_cast<unsigned>(leftovers.subscriptions), ctx->app_id);
    }

    close_fds(ctx->app_instance_id);

    // The static destructors run with the last unload, and use what is released after the one below
    while (code.end != 0 && has_shared_unload(code.start)) {
        delay_ticks(1);
    }

    // The app's memory and files are only released after unloading, since its static destructors can still free and close them.
#ifndef ESP_PLATFORM
    if (exiting) {
        auto* deferred = current_deferred_unload;
        deferred->loader = ctx->loader;
        deferred->runtime = ctx->runtime;
        deferred->shared_code = shared_code;
        deferred->app_instance_id = ctx->app_instance_id;
        strncpy(deferred->app_id, ctx->app_id, sizeof(deferred->app_id) - 1);
        DeferredUnload::pending.fetch_add(1, std::memory_order_release);
    } else
#endif
    {
        ctx->loader->unload(ctx->runtime);
        finish_shared_unload(shared_code);
        release_unloaded(ctx->app_instance_id, ctx->app_id);
    }
#ifdef ESP_PLATFORM
    (void)exiting;
#endif

    if (!ctx->cleanup && (ctx->allocCount > 0 || ctx->allocBytes > 0)) {
        LOG_W(TAG, "[instance %lu] %ld allocations (%lld bytes) not freed", ctx->app_instance_id, static_cast<long>(ctx->allocCount), static_cast<long long>(ctx->allocBytes));
    }

    deliver_result_to_parent_if_any(ctx->app_instance_id, result);

    // The terminal marker for every exit path: an app instance is Stopped exactly when its
    // AppMainFn/AppLoaderApi::run() has returned, whether that return was self-initiated or in
    // response to APP_EVENT_CLOSE.
    set_state(ctx->app_instance_id, APP_INSTANCE_STATE_STOPPED);

    app_arguments_free_null_terminated(ctx->argv);

    AppInstanceId app_instance_id = ctx->app_instance_id;
    StackType_t* stack_buffer = ctx->stackBuffer;
    StaticTask_t* task_tcb = ctx->taskTcb;
    delete ctx;

    LOG_I(TAG, "[instance %lu] Task finished", app_instance_id);

    // Nothing else is guaranteed to call app_scheduler_stop() for this instance, as the common case is the app just
    // closing itself. This comes last, so a waiter can't observe "stopped" before the task is done with the instance.
    app_instance_finish(app_instance_id);

    LOG_I(TAG, "[instance %lu] minimum free stack space: %d bytes", app_instance_id, uxTaskGetStackHighWaterMark(nullptr));
#ifdef ESP_PLATFORM
    // Statically-allocated stack/TCB (see app_scheduler_start()) - can't self-delete, see reap_self().
    reap_self(stack_buffer, task_tcb);
#else
    vTaskDelete(nullptr);
#endif
}

bool has_cleanup_flag(const char* manifest_id) {
    if (manifest_id[0] == '\0') {
        return false;
    }
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.manifests.find(manifest_id);
    const bool cleanup = iterator != ledger.manifests.end() && (iterator->second->flags & APP_MANIFEST_FLAG_CLEANUP) != 0;
    mutex_unlock(&ledger.mutex);
    return cleanup;
}

} // namespace

extern "C" {

AppCompletionSignal* app_completion_create() {
    auto* completion = new (std::nothrow) AppCompletionSignal();
    if (completion == nullptr) {
        return nullptr;
    }
    completion->semaphore = xSemaphoreCreateBinary();
    if (completion->semaphore == nullptr) {
        delete completion;
        return nullptr;
    }
    return completion;
}

void app_instance_finish(AppInstanceId app_instance_id) {
    // Stream-backed entries wake/mark closed whoever is on the other end (e.g. a parent reading this instance's stdout)
    auto& ledger = app_ledger();
    mutex_lock(&ledger.mutex);
    auto iterator = ledger.instances.find(app_instance_id);
    check(iterator != ledger.instances.end());
    AppCompletionSignal* completion = iterator->second.completion;
    app_fd_table_teardown(&iterator->second.fd_table);
    ledger.instances.erase(iterator);
    mutex_unlock(&ledger.mutex);

    xSemaphoreGive(completion->semaphore);
    release_completion_signal(completion);
}

error_t app_scheduler_start(AppInstanceId app_instance_id, const AppStartContext* start_context) {
    const AppLocation location = start_context->location;
    const AppStackConfig stack = start_context->stack;
    const int argc = start_context->argc;

    const AppLoaderApi* loader = find_loader_api(location.type);
    if (loader == nullptr) {
        LOG_E(TAG, "[instance %lu] No app loader is registered (service '%s' not found)", app_instance_id, loader_service_id_for(location.type));
        return ERROR_NOT_FOUND;
    }

    void* runtime = nullptr;
#ifndef ESP_PLATFORM
    finish_deferred_unloads();
#endif
    error_t load_result = loader->load(location, &runtime);
    if (load_result != ERROR_NONE) {
        LOG_E(TAG, "[instance %lu] Failed to load app: %s", app_instance_id, error_to_string(load_result));
        return load_result;
    }

    CodeRange code {};
    if (loader->get_code_range != nullptr) {
        loader->get_code_range(runtime, &code);
        set_code(app_instance_id, code);
    }

    // Loading can take long, and nothing has run yet that could react to the stop
    if (is_stopping(app_instance_id)) {
        LOG_I(TAG, "[instance %lu] Stopped while loading", app_instance_id);
        loader->unload(runtime);
        return ERROR_CANCELLED;
    }

    if (stack.depth == 0) {
        LOG_W(TAG, "[instance %lu] using default stack depth", app_instance_id);
    }
    size_t effective_stack_depth = stack.depth != 0 ? stack.depth : APP_DEFAULT_STACK_DEPTH;

    char** argv = app_arguments_copy(argc, start_context->argv);
    if (argc > 0 && argv == nullptr) {
        LOG_W(TAG, "[instance %lu] Failed to allocate app", app_instance_id);
        loader->unload(runtime);
        return ERROR_OUT_OF_MEMORY;
    }

#ifdef ESP_PLATFORM
    // ESP-IDF's FreeRTOS port has configSUPPORT_STATIC_ALLOCATION, POSIX doesn't
    // Try the desired capability first (if any). If it fails or isn't specified, use the fallback/default alloc behaviour (use internal memory).
    StackType_t* stack_buffer = nullptr;
    if (stack.desired_memory_capability != 0) {
        MemoryPolicy requested_policy = { .required = stack.desired_memory_capability, .desired = 0, .alignment = 0 };
        stack_buffer = static_cast<StackType_t*>(memory_alloc_with_policy(effective_stack_depth * sizeof(StackType_t), &requested_policy));
    }
    if (stack_buffer == nullptr) {
        MemoryPolicy internal_policy = { .required = MEMORY_CAPABILITY_INTERNAL, .desired = 0, .alignment = 0 };
        stack_buffer = static_cast<StackType_t*>(memory_alloc_with_policy(effective_stack_depth * sizeof(StackType_t), &internal_policy));
    }
    if (stack_buffer == nullptr) {
        LOG_E(TAG, "[instance %lu] Failed to allocate app", app_instance_id);
        loader->unload(runtime);
        app_arguments_free(argc, argv);
        return ERROR_OUT_OF_MEMORY;
    }

    auto* task_tcb = static_cast<StaticTask_t*>(memory_alloc_with_policy(sizeof(StaticTask_t), &APP_TASK_TCB_POLICY));
    if (task_tcb == nullptr) {
        LOG_E(TAG, "[instance %lu] Failed to allocate app", app_instance_id);
        memory_free(stack_buffer);
        loader->unload(runtime);
        app_arguments_free(argc, argv);
        return ERROR_OUT_OF_MEMORY;
    }
#else
    StackType_t* stack_buffer = nullptr;
    StaticTask_t* task_tcb = nullptr;
#endif

    auto* context = new (std::nothrow) TaskContext {
        .app_id = {},
        .loader = loader,
        .runtime = runtime,
        .app_instance_id = app_instance_id,
        .argv = argv,
        .stackBuffer = stack_buffer,
        .taskTcb = task_tcb,
        .allocCount = 0,
        .allocBytes = 0,
        .cleanup = false,
    };

    if (context != nullptr) {
        strncpy(context->app_id, start_context->id, sizeof(context->app_id) - 1);
    }
    if (context == nullptr) {
        LOG_E(TAG, "[instance %lu] Failed to allocate app", app_instance_id);
#ifdef ESP_PLATFORM
        memory_free(task_tcb);
        memory_free(stack_buffer);
#endif
        loader->unload(runtime);
        app_arguments_free(argc, argv);
        return ERROR_OUT_OF_MEMORY;
    }

    // Apps without code to unload are part of the firmware, and end their own tasks
    context->cleanup = has_cleanup_flag(start_context->id);
    if (code.end != 0 || context->cleanup) {
        if (app_resources_register(app_instance_id, code, context->cleanup) != ERROR_NONE) {
            LOG_W(TAG, "[instance %lu] Failed to track resources", app_instance_id);
        }
    }

    char task_name[16];
    snprintf(task_name, sizeof(task_name), "app_%lu", static_cast<unsigned long>(app_instance_id));

    // Created at idle priority so it can't preempt us before vTaskSuspend() below runs, then suspended immediately -
    // the ledger must record the handle (set_task()) before the task can possibly observe or erase its own entry.
    // (see app_scheduler_stop()'s liveness check and app_task_main()'s exit path)
#ifdef ESP_PLATFORM
    TaskHandle_t task_handle = xTaskCreateStatic(app_task_main, task_name, effective_stack_depth, context, tskIDLE_PRIORITY, stack_buffer, task_tcb);
#else
    TaskHandle_t task_handle = nullptr;
    if (xTaskCreate(app_task_main, task_name, effective_stack_depth, context, tskIDLE_PRIORITY, &task_handle) != pdPASS) {
        task_handle = nullptr;
    }
#endif
    if (task_handle == nullptr) {
        app_resources_release(app_instance_id);
        delete context;
#ifdef ESP_PLATFORM
        memory_free(task_tcb);
        memory_free(stack_buffer);
#endif
        loader->unload(runtime);
        app_arguments_free(argc, argv);
        return ERROR_OUT_OF_MEMORY;
    }
    vTaskSuspend(task_handle);

    set_task(app_instance_id, task_handle);
    vTaskPrioritySet(task_handle, APP_TASK_PRIORITY);
    vTaskResume(task_handle);

    memory_log_stats();

    return ERROR_NONE;
}

error_t app_scheduler_stop(AppInstanceId app_instance_id, TickType_t join_timeout) {
    if (app_scheduler_current_app_id() == app_instance_id) {
        LOG_E(TAG, "Can't call app_scheduler_stop() from the owning task");
        return ERROR_NOT_ALLOWED;
    }

    AppCompletionSignal* completion = acquire_completion_signal(app_instance_id);
    if (completion == nullptr) {
        return ERROR_NONE;
    }

    // Marked as soon as the app has been told to close, not once its task has actually
    // unwound - so app_manager_get_state() reflects the
    // closure immediately, without waiting on whatever teardown the app still has left to do.
    set_state(app_instance_id, APP_INSTANCE_STATE_STOPPING);

    // An app with an event subscription receives this as APP_EVENT_CLOSE, see app/signal.h.
    // Stays pending for an app that is starting.
    app_signal_send(app_instance_id, SIGTERM);

    const BaseType_t taken = xSemaphoreTake(completion->semaphore, join_timeout);
    if (taken == pdTRUE) {
        // For the other callers that wait for the same instance
        xSemaphoreGive(completion->semaphore);
    }
    release_completion_signal(completion);

    if (taken == pdFALSE) {
        LOG_W(TAG, "App instance %u did not stop in time", app_instance_id);
        return ERROR_TIMEOUT;
    }
    return ERROR_NONE;
}

AppInstanceId app_scheduler_current_app_id(void) {
    return get_current_app_id();
}

void app_scheduler_set_current_app_id(AppInstanceId app_instance_id) {
    set_current_app_id(app_instance_id);
}

void app_memory_record_alloc(size_t size) {
    // Checked first: thread_local can't be read before the scheduler starts on ESP32
    if (get_current_app_id() == 0) {
        return;
    }
    TaskContext* ctx = current_task_context;
    if (ctx != nullptr && !app_tracking_is_paused()) {
        ctx->allocCount++;
        ctx->allocBytes += static_cast<int64_t>(size);
    }
}

void app_memory_record_free(size_t size) {
    if (get_current_app_id() == 0) {
        return;
    }
    TaskContext* ctx = current_task_context;
    if (ctx != nullptr && !app_tracking_is_paused()) {
        ctx->allocCount--;
        ctx->allocBytes -= static_cast<int64_t>(size);
    }
}

bool app_scheduler_owns_file(const FILE* file) {
#ifdef ESP_PLATFORM
    return app_scheduler_is_main_task() && file != nullptr && current_task_context->stdinStream == file;
#else
    (void)file;
    return false;
#endif
}

bool app_scheduler_is_main_task(void) {
    // Checked first: thread_local can't be read before the scheduler starts on ESP32
    return get_current_app_id() != 0 && current_task_context != nullptr;
}

void app_scheduler_exit_current(int32_t status) {
    // Checked first: thread_local can't be read before the scheduler starts on ESP32
    if (get_current_app_id() == 0) {
        return;
    }
    TaskContext* ctx = current_task_context;
    if (ctx == nullptr || exit_block_depth != 0) {
        return;
    }
    current_task_context = nullptr;
    finish_app_task(ctx, status, true);
}

void app_scheduler_block_exit() {
    exit_block_depth++;
}

void app_scheduler_allow_exit() {
    check(exit_block_depth > 0);
    exit_block_depth--;
}

error_t app_scheduler_add_listener(AppInstanceListener listener) {
    for (auto& slot : listeners) {
        AppInstanceListener current = nullptr;
        if (slot.compare_exchange_strong(current, listener) || current == listener) {
            return ERROR_NONE;
        }
    }
    return ERROR_RESOURCE;
}

} // extern "C"
