// SPDX-License-Identifier: Apache-2.0

// Symbols resolved for ELF apps ahead of every other module's (see app_esp32_symbol_resolver()).
// Firmware code calling the same functions never gets here.
// Pending signals are delivered here, at the entry and again when a call was interrupted by one,
// since the app holds no lock of the system itself there.
// Allocations are counted per app instance (see app/memory.h).
// Tasks and timers are tracked, and memory and files for apps that request cleanup (see app/resources.h).
#include <app/libc.h>
#include <app/memory.h>
#include <app/resources.h>
#include <app/scheduler.h>
#include <app/signal.h>

#include <esp_heap_caps.h>

#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <freertos/timers.h>

#include <tactility/check.h>
#include <tactility/concurrent/task_suspend.h>
#include <tactility/log.h>
#include <tactility/module.h>

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/poll.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>

// Internal function of ESP-IDF's pthread component
extern "C" void pthread_internal_local_storage_destructor_callback(TaskHandle_t handle);

namespace {

constexpr auto* TAG = "app_esp32";

// Ends only the app when this runs on its main task, like an exit() would. Returns otherwise.
void exit_app_after_abort(const char* what) {
    if (app_scheduler_current_app_id() != 0) {
        LOG_E(TAG, "[instance %lu] %s, ending the app", static_cast<unsigned long>(app_scheduler_current_app_id()), what);
        app_scheduler_exit_current(128 + SIGABRT);
    }
}

// Called where the standard library would throw an exception
[[noreturn]] void app_throw(const char* what) {
    exit_app_after_abort(what);
    abort();
}

ssize_t app_read(int fd, void* buffer, size_t size) {
    app_signal_deliver_pending();
    const ssize_t result = read(fd, buffer, size);
    if (result < 0 && errno == EINTR) {
        app_signal_deliver_pending();
    }
    return result;
}

ssize_t app_write(int fd, const void* buffer, size_t size) {
    app_signal_deliver_pending();
    const ssize_t result = write(fd, buffer, size);
    if (result < 0 && errno == EINTR) {
        app_signal_deliver_pending();
    }
    return result;
}

int app_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    app_signal_deliver_pending();
    const int result = poll(fds, nfds, timeout);
    if (result < 0 && errno == EINTR) {
        app_signal_deliver_pending();
    }
    return result;
}

int app_usleep(useconds_t usec) {
    app_signal_deliver_pending();
    int result;
    if (!app_libc_try_usleep(usec, &result)) {
        return usleep(usec);
    }
    app_signal_deliver_pending();
    return result;
}

unsigned int app_sleep(unsigned int seconds) {
    app_signal_deliver_pending();
    unsigned int result;
    if (!app_libc_try_sleep(seconds, &result)) {
        return sleep(seconds);
    }
    app_signal_deliver_pending();
    return result;
}

int app_kill(pid_t pid, int sig) {
    const int result = kill(pid, sig);
    // A signal sent to the app itself is delivered before kill() returns
    app_signal_deliver_pending();
    return result;
}

pid_t app_getpid() {
    int result;
    return app_libc_try_getpid(&result) ? result : 0;
}

// ESP-IDF's raise() reaches a stub that doesn't know apps
int app_raise(int sig) {
    return app_kill(app_getpid(), sig);
}

pid_t app_getppid() {
    int result;
    return app_libc_try_getppid(&result) ? result : 0;
}

void* record_alloc(void* ptr) {
    if (ptr != nullptr) {
        app_memory_record_alloc(heap_caps_get_allocated_size(ptr));
        app_resources_track_alloc(ptr);
    }
    return ptr;
}

void record_free(void* ptr) {
    if (ptr != nullptr) {
        app_memory_record_free(heap_caps_get_allocated_size(ptr));
        app_resources_untrack_alloc(ptr);
    }
}

void* app_malloc(size_t size) {
    return record_alloc(malloc(size));
}

void* app_calloc(size_t count, size_t size) {
    return record_alloc(calloc(count, size));
}

void* app_realloc(void* ptr, size_t size) {
    const size_t old_size = (ptr != nullptr) ? heap_caps_get_allocated_size(ptr) : 0;
    // Untracked before ptr may be freed
    app_resources_untrack_alloc(ptr);
    void* result = realloc(ptr, size);
    // A failed realloc() leaves the old block allocated
    if (result != nullptr || size == 0) {
        if (ptr != nullptr) {
            app_memory_record_free(old_size);
        }
        record_alloc(result);
    } else if (ptr != nullptr) {
        app_resources_track_alloc(ptr);
    }
    return result;
}

void app_free(void* ptr) {
    record_free(ptr);
    free(ptr);
}

char* app_strdup(const char* s) {
    return static_cast<char*>(record_alloc(strdup(s)));
}

char* app_strndup(const char* s, size_t n) {
    return static_cast<char*>(record_alloc(strndup(s, n)));
}

void* app_heap_caps_malloc(size_t size, uint32_t caps) {
    return record_alloc(heap_caps_malloc(size, caps));
}

void* app_heap_caps_calloc(size_t count, size_t size, uint32_t caps) {
    return record_alloc(heap_caps_calloc(count, size, caps));
}

void* app_heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps) {
    return record_alloc(heap_caps_aligned_alloc(alignment, size, caps));
}

void app_heap_caps_free(void* ptr) {
    record_free(ptr);
    heap_caps_free(ptr);
}

// Without exceptions, the function of the standard library aborts when there is no memory
void* app_operator_new_nothrow(size_t size, const std::nothrow_t&) {
    return record_alloc(malloc(size != 0 ? size : 1));
}

void* app_operator_new(size_t size) {
    void* ptr = app_operator_new_nothrow(size, std::nothrow);
    if (ptr == nullptr) {
        app_throw("out of memory");
    }
    return ptr;
}

void app_operator_delete(void* ptr) {
    record_free(ptr);
    ::operator delete(ptr);
}

void app_operator_delete_array(void* ptr) {
    record_free(ptr);
    ::operator delete[](ptr);
}

void app_operator_delete_sized(void* ptr, size_t) {
    app_operator_delete(ptr);
}

void app_operator_delete_array_sized(void* ptr, size_t) {
    app_operator_delete_array(ptr);
}

// region Files

int app_open(const char* path, int flags, ...) {
    va_list args;
    va_start(args, flags);
    const mode_t mode = (flags & O_CREAT) ? static_cast<mode_t>(va_arg(args, int)) : 0;
    va_end(args);
    const int fd = open(path, flags, mode);
    if (fd >= 0) {
        app_resources_track_fd(fd);
    }
    return fd;
}

int app_close(int fd) {
    app_resources_untrack_fd(fd);
    return close(fd);
}

FILE* app_fopen(const char* path, const char* mode) {
    FILE* file = fopen(path, mode);
    if (file != nullptr) {
        app_resources_track_file(file);
    }
    return file;
}

FILE* app_fdopen(int fd, const char* mode) {
    FILE* file = fdopen(fd, mode);
    if (file != nullptr) {
        // Closed through the FILE from now on
        app_resources_untrack_fd(fd);
        app_resources_track_file(file);
    }
    return file;
}

FILE* app_tmpfile() {
    FILE* file = tmpfile();
    if (file != nullptr) {
        app_resources_track_file(file);
    }
    return file;
}

FILE* app_freopen(const char* path, const char* mode, FILE* file) {
    if (app_scheduler_owns_file(file)) {
        return freopen(path, mode, file);
    }
    // Untracked first, as a failure frees the file
    app_resources_untrack_file(file);
    FILE* result = freopen(path, mode, file);
    if (result != nullptr) {
        app_resources_track_file(result);
    }
    return result;
}

int app_fclose(FILE* file) {
    if (app_scheduler_owns_file(file)) {
        // The scheduler frees this stream when the app ends
        return close(fileno(file));
    }
    app_resources_untrack_file(file);
    return fclose(file);
}

DIR* app_opendir(const char* path) {
    DIR* dir = opendir(path);
    if (dir != nullptr) {
        app_resources_track_dir(dir);
    }
    return dir;
}

int app_closedir(DIR* dir) {
    app_resources_untrack_dir(dir);
    return closedir(dir);
}

// endregion

// region FreeRTOS tasks

struct TaskStart {
    TaskFunction_t function;
    void* parameter;
    AppInstanceId app_instance_id;
};

TaskStart* task_start_create(TaskFunction_t function, void* parameter) {
    auto* start = static_cast<TaskStart*>(malloc(sizeof(TaskStart)));
    if (start != nullptr) {
        *start = { function, parameter, app_resources_owner_of(reinterpret_cast<const void*>(function)) };
        app_resources_track_task_start(start->app_instance_id, start);
    }
    return start;
}

void task_trampoline(void* context) {
    auto* start = static_cast<TaskStart*>(context);
    // Only fails when app_resources_release() is about to delete this task
    if (!app_resources_enter_task(start->app_instance_id)) {
        vTaskSuspend(nullptr);
    }
    const TaskStart copy = *start;
    app_resources_untrack_task_start(copy.app_instance_id, start);
    free(start);
    copy.function(copy.parameter);
}

bool delete_task(void* handle, bool force) {
    const auto task = static_cast<TaskHandle_t>(handle);
    if (!task_suspend_unless_locked(task) && !force) {
        return false;
    }
    vTaskDelete(task);
    return true;
}

bool delete_task_with_caps(void* handle, bool force) {
    const auto task = static_cast<TaskHandle_t>(handle);
    if (!task_suspend_unless_locked(task) && !force) {
        return false;
    }
    vTaskDeleteWithCaps(task);
    return true;
}

struct TaskCreate {
    TaskStart* start;
    const char* name;
    uint32_t stack_depth;
    UBaseType_t priority;
    BaseType_t core;
    // xTaskCreateStaticPinnedToCore() only
    StackType_t* stack_buffer;
    StaticTask_t* task_buffer;
    // xTaskCreatePinnedToCoreWithCaps() only
    bool with_caps;
    UBaseType_t memory_caps;
    TaskHandle_t created;
};

bool create_task(void* context, void** out_handle) {
    auto* create = static_cast<TaskCreate*>(context);
    TaskHandle_t handle = nullptr;
    if (create->stack_buffer != nullptr) {
        handle = xTaskCreateStaticPinnedToCore(task_trampoline, create->name, create->stack_depth, create->start, create->priority, create->stack_buffer, create->task_buffer, create->core);
    } else if (create->with_caps) {
        if (xTaskCreatePinnedToCoreWithCaps(task_trampoline, create->name, create->stack_depth, create->start, create->priority, &handle, create->core, create->memory_caps) != pdPASS) {
            handle = nullptr;
        }
    } else if (xTaskCreatePinnedToCore(task_trampoline, create->name, create->stack_depth, create->start, create->priority, &handle, create->core) != pdPASS) {
        handle = nullptr;
    }
    create->created = handle;
    *out_handle = handle;
    return handle != nullptr;
}

/** @return the created task, or nullptr */
TaskHandle_t create_tracked_task(TaskFunction_t function, void* parameter, TaskCreate create) {
    create.start = task_start_create(function, parameter);
    if (create.start == nullptr) {
        return nullptr;
    }
    if (!app_resources_create_task(create.start->app_instance_id, create_task, &create, create.with_caps ? delete_task_with_caps : delete_task, nullptr)) {
        app_resources_untrack_task_start(create.start->app_instance_id, create.start);
        free(create.start);
        return nullptr;
    }
    return create.created;
}

BaseType_t app_xTaskCreatePinnedToCore(TaskFunction_t function, const char* name, uint32_t stack_depth, void* parameter, UBaseType_t priority, TaskHandle_t* out_handle, BaseType_t core) {
    if (app_resources_owner_of(reinterpret_cast<const void*>(function)) == 0) {
        return xTaskCreatePinnedToCore(function, name, stack_depth, parameter, priority, out_handle, core);
    }
    TaskHandle_t handle = create_tracked_task(function, parameter, { nullptr, name, stack_depth, priority, core, nullptr, nullptr, false, 0, nullptr });
    if (out_handle != nullptr) {
        *out_handle = handle;
    }
    return handle != nullptr ? pdPASS : errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
}

BaseType_t app_xTaskCreate(TaskFunction_t function, const char* name, configSTACK_DEPTH_TYPE stack_depth, void* parameter, UBaseType_t priority, TaskHandle_t* out_handle) {
    return app_xTaskCreatePinnedToCore(function, name, stack_depth, parameter, priority, out_handle, tskNO_AFFINITY);
}

TaskHandle_t app_xTaskCreateStaticPinnedToCore(TaskFunction_t function, const char* name, uint32_t stack_depth, void* parameter, UBaseType_t priority, StackType_t* stack_buffer, StaticTask_t* task_buffer, BaseType_t core) {
    if (app_resources_owner_of(reinterpret_cast<const void*>(function)) == 0) {
        return xTaskCreateStaticPinnedToCore(function, name, stack_depth, parameter, priority, stack_buffer, task_buffer, core);
    }
    return create_tracked_task(function, parameter, { nullptr, name, stack_depth, priority, core, stack_buffer, task_buffer, false, 0, nullptr });
}

TaskHandle_t app_xTaskCreateStatic(TaskFunction_t function, const char* name, uint32_t stack_depth, void* parameter, UBaseType_t priority, StackType_t* stack_buffer, StaticTask_t* task_buffer) {
    return app_xTaskCreateStaticPinnedToCore(function, name, stack_depth, parameter, priority, stack_buffer, task_buffer, tskNO_AFFINITY);
}

BaseType_t app_xTaskCreatePinnedToCoreWithCaps(TaskFunction_t function, const char* name, configSTACK_DEPTH_TYPE stack_depth, void* parameter, UBaseType_t priority, TaskHandle_t* out_handle, BaseType_t core, UBaseType_t memory_caps) {
    if (app_resources_owner_of(reinterpret_cast<const void*>(function)) == 0) {
        return xTaskCreatePinnedToCoreWithCaps(function, name, stack_depth, parameter, priority, out_handle, core, memory_caps);
    }
    TaskHandle_t handle = create_tracked_task(function, parameter, { nullptr, name, stack_depth, priority, core, nullptr, nullptr, true, memory_caps, nullptr });
    if (out_handle != nullptr) {
        *out_handle = handle;
    }
    return handle != nullptr ? pdPASS : errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
}

BaseType_t app_xTaskCreateWithCaps(TaskFunction_t function, const char* name, configSTACK_DEPTH_TYPE stack_depth, void* parameter, UBaseType_t priority, TaskHandle_t* out_handle, UBaseType_t memory_caps) {
    return app_xTaskCreatePinnedToCoreWithCaps(function, name, stack_depth, parameter, priority, out_handle, tskNO_AFFINITY, memory_caps);
}

/** Deleting the main task of an app ends the app */
void exit_app_when_deleting_main_task(TaskHandle_t handle) {
    if (handle == nullptr || handle == xTaskGetCurrentTaskHandle()) {
        // Returns on any other task
        app_scheduler_exit_current(0);
    }
}

void app_vTaskDelete(TaskHandle_t handle) {
    exit_app_when_deleting_main_task(handle);
    app_resources_untrack_task(handle != nullptr ? handle : xTaskGetCurrentTaskHandle());
    vTaskDelete(handle);
}

void app_vTaskDeleteWithCaps(TaskHandle_t handle) {
    exit_app_when_deleting_main_task(handle);
    app_resources_untrack_task(handle != nullptr ? handle : xTaskGetCurrentTaskHandle());
    vTaskDeleteWithCaps(handle);
}

// endregion

// region FreeRTOS timers

TimerHandle_t app_xTimerCreate(const char* name, TickType_t period, BaseType_t auto_reload, void* id, TimerCallbackFunction_t callback) {
    const TimerHandle_t handle = xTimerCreate(name, period, auto_reload, id, callback);
    const AppInstanceId app_instance_id = app_resources_owner_of(reinterpret_cast<const void*>(callback));
    if (handle != nullptr && app_instance_id != 0) {
        app_resources_track_timer(app_instance_id, handle);
    }
    return handle;
}

#if tskKERNEL_VERSION_MAJOR >= 11
#define TIMER_COMMAND_FUNCTION xTimerGenericCommandFromTask
#else
#define TIMER_COMMAND_FUNCTION xTimerGenericCommand
#endif

BaseType_t app_timer_command(TimerHandle_t handle, BaseType_t command, TickType_t value, BaseType_t* higher_priority_task_woken, TickType_t timeout) {
    // Nothing can be locked in an interrupt
    if (command < tmrFIRST_FROM_ISR_COMMAND) {
        return app_resources_send_timer_command(handle, command, value, timeout);
    }
    return TIMER_COMMAND_FUNCTION(handle, command, value, higher_priority_task_woken, timeout);
}

// endregion

// region pthreads

struct ThreadStart {
    void* (*function)(void*);
    void* argument;
    AppInstanceId app_instance_id;
};

// A pthread is tracked by its pthread_t, but deleted through the FreeRTOS task that runs it
std::mutex thread_tasks_mutex;
std::unordered_map<pthread_t, TaskHandle_t> thread_tasks;

void* thread_key(pthread_t thread) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(thread));
}

void thread_ended() {
    // Runs the destructors of the app's keys while its code can't be unloaded yet
    pthread_internal_local_storage_destructor_callback(nullptr);
    const pthread_t self = pthread_self();
    app_resources_untrack_task(thread_key(self));
    std::lock_guard lock(thread_tasks_mutex);
    thread_tasks.erase(self);
}

void* thread_trampoline(void* context) {
    auto* start = static_cast<ThreadStart*>(context);
    if (!app_resources_enter_task(start->app_instance_id)) {
        return nullptr;
    }
    const ThreadStart copy = *start;
    app_resources_untrack_task_start(copy.app_instance_id, start);
    free(start);
    {
        std::lock_guard lock(thread_tasks_mutex);
        thread_tasks[pthread_self()] = xTaskGetCurrentTaskHandle();
    }
    void* result = copy.function(copy.argument);
    thread_ended();
    return result;
}

// ESP-IDF's own bookkeeping of the thread leaks
bool delete_thread(void* handle, bool force) {
    const auto thread = static_cast<pthread_t>(reinterpret_cast<uintptr_t>(handle));
    TaskHandle_t task;
    {
        std::lock_guard lock(thread_tasks_mutex);
        auto iterator = thread_tasks.find(thread);
        if (iterator == thread_tasks.end()) {
            return true;
        }
        task = iterator->second;
    }
    // Without the lock, as the thread can need it. The thread can't end, as that takes the lock of the resource tracking.
    if (!task_suspend_unless_locked(task) && !force) {
        return false;
    }
    {
        std::lock_guard lock(thread_tasks_mutex);
        thread_tasks.erase(thread);
    }
    // Without the lock, as this can run the destructors of the app's keys
    vTaskDelete(task);
    return true;
}

/** ESP-IDF's function crashes on a task that isn't a pthread, such as the main task of an app. Those are identified by their task handle. */
pthread_t app_pthread_self() {
    const TaskHandle_t task = xTaskGetCurrentTaskHandle();
    std::lock_guard lock(thread_tasks_mutex);
    for (const auto& [thread, thread_task] : thread_tasks) {
        if (thread_task == task) {
            return thread;
        }
    }
    return static_cast<pthread_t>(reinterpret_cast<uintptr_t>(task));
}

struct ThreadCreate {
    pthread_t* thread;
    const pthread_attr_t* attributes;
    ThreadStart* start;
};

bool create_thread(void* context, void** out_handle) {
    const auto* create = static_cast<const ThreadCreate*>(context);
    if (pthread_create(create->thread, create->attributes, thread_trampoline, create->start) != 0) {
        return false;
    }
    *out_handle = thread_key(*create->thread);
    return true;
}

int app_pthread_create(pthread_t* thread, const pthread_attr_t* attributes, void* (*function)(void*), void* argument) {
    const AppInstanceId app_instance_id = app_resources_owner_of(reinterpret_cast<const void*>(function));
    if (app_instance_id == 0) {
        return pthread_create(thread, attributes, function, argument);
    }
    auto* start = static_cast<ThreadStart*>(malloc(sizeof(ThreadStart)));
    if (start == nullptr) {
        return ENOMEM;
    }
    *start = { function, argument, app_instance_id };
    app_resources_track_task_start(app_instance_id, start);
    ThreadCreate create { thread, attributes, start };
    if (!app_resources_create_task(app_instance_id, create_thread, &create, delete_thread, nullptr)) {
        app_resources_untrack_task_start(app_instance_id, start);
        free(start);
        return EAGAIN;
    }
    return 0;
}

void app_pthread_exit(void* result) {
    exit_app_when_deleting_main_task(nullptr);
    thread_ended();
    pthread_exit(result);
}

// The idle task calls the destructors for tasks that aren't pthreads, which can be after the app was unloaded.
// So the keys are deleted when their app ends.
std::mutex thread_keys_mutex;
std::unordered_map<pthread_key_t, AppInstanceId> thread_keys;

int app_pthread_key_create(pthread_key_t* key, void (*destructor)(void*)) {
    AppInstanceId app_instance_id = app_resources_owner_of(reinterpret_cast<const void*>(destructor));
    if (app_instance_id == 0) {
        app_instance_id = app_resources_current_app();
    }
    std::lock_guard lock(thread_keys_mutex);
    const int result = pthread_key_create(key, destructor);
    if (result == 0 && app_instance_id != 0) {
        thread_keys[*key] = app_instance_id;
    }
    return result;
}

int app_pthread_key_delete(pthread_key_t key) {
    const AppInstanceId app_instance_id = app_resources_current_app();
    std::lock_guard lock(thread_keys_mutex);
    const auto iterator = thread_keys.find(key);
    if (iterator != thread_keys.end()) {
        // Another app can have a key with the same value after the key of this app was deleted
        if (app_instance_id != 0 && iterator->second != app_instance_id) {
            return EINVAL;
        }
        thread_keys.erase(iterator);
    }
    return pthread_key_delete(key);
}

// endregion

// region Abort

[[noreturn]] void app_abort() {
    exit_app_after_abort("abort() was called");
    abort();
}

[[noreturn]] void app_assert_func(const char* file, int line, const char* function, const char* expression) {
    LOG_E(TAG, "assert failed: %s %s:%d (%s)", function != nullptr ? function : "", file, line, expression);
    exit_app_after_abort("assert failed");
    __assert_func(file, line, function, expression);
}

[[noreturn]] void app_crash() {
    exit_app_after_abort("check failed");
    __crash();
}

[[noreturn]] void app_check_failed(const char* message, const char* file, int line) {
    LOG_E(TAG, "Check failed: %s at %s:%d", message, file, line);
    exit_app_after_abort("check failed");
    __check_failed(message, file, line);
}

[[noreturn]] void app_throw_bad_alloc() {
    app_throw("std::bad_alloc");
}

[[noreturn]] void app_throw_bad_array_new_length() {
    app_throw("std::bad_array_new_length");
}

[[noreturn]] void app_throw_bad_function_call() {
    app_throw("std::bad_function_call");
}

[[noreturn]] void app_throw_length_error(const char* what) {
    LOG_E(TAG, "std::length_error: %s", what);
    app_throw("std::length_error");
}

[[noreturn]] void app_throw_logic_error(const char* what) {
    LOG_E(TAG, "std::logic_error: %s", what);
    app_throw("std::logic_error");
}

[[noreturn]] void app_throw_out_of_range(const char* format, ...) {
    char what[128];
    va_list args;
    va_start(args, format);
    vsnprintf(what, sizeof(what), format, args);
    va_end(args);
    LOG_E(TAG, "std::out_of_range: %s", what);
    app_throw("std::out_of_range");
}

[[noreturn]] void app_throw_system_error(int error) {
    LOG_E(TAG, "std::system_error: %d", error);
    app_throw("std::system_error");
}

[[noreturn]] void app_pure_virtual() {
    app_throw("pure virtual function called");
}

// endregion

} // namespace

void app_symbols_on_app_instance(const AppInstanceInfo* info, AppInstancePhase phase) {
    // Static destructors can create keys while the code is unloaded
    if (phase != APP_INSTANCE_PHASE_ENDED && phase != APP_INSTANCE_PHASE_UNLOADED) {
        return;
    }
    std::lock_guard lock(thread_keys_mutex);
    std::erase_if(thread_keys, [info](const auto& entry) {
        if (entry.second != info->id) {
            return false;
        }
        pthread_key_delete(entry.first);
        return true;
    });
}

extern "C" {

extern const ModuleSymbol app_esp32_symbols[] = {
    { "read", reinterpret_cast<void*>(app_read) },
    { "write", reinterpret_cast<void*>(app_write) },
    { "poll", reinterpret_cast<void*>(app_poll) },
    { "usleep", reinterpret_cast<void*>(app_usleep) },
    { "sleep", reinterpret_cast<void*>(app_sleep) },
    { "kill", reinterpret_cast<void*>(app_kill) },
    { "getpid", reinterpret_cast<void*>(app_getpid) },
    { "raise", reinterpret_cast<void*>(app_raise) },
    { "getppid", reinterpret_cast<void*>(app_getppid) },
    { "malloc", reinterpret_cast<void*>(app_malloc) },
    { "calloc", reinterpret_cast<void*>(app_calloc) },
    { "realloc", reinterpret_cast<void*>(app_realloc) },
    { "free", reinterpret_cast<void*>(app_free) },
    { "strdup", reinterpret_cast<void*>(app_strdup) },
    { "strndup", reinterpret_cast<void*>(app_strndup) },
    { "_Znwj", reinterpret_cast<void*>(app_operator_new) }, // operator new(unsigned int)
    { "_Znaj", reinterpret_cast<void*>(app_operator_new) }, // operator new[](unsigned int)
    { "_ZnwjRKSt9nothrow_t", reinterpret_cast<void*>(app_operator_new_nothrow) }, // operator new(unsigned int, std::nothrow_t const&)
    { "_ZnajRKSt9nothrow_t", reinterpret_cast<void*>(app_operator_new_nothrow) }, // operator new[](unsigned int, std::nothrow_t const&)
    { "_ZdlPv", reinterpret_cast<void*>(app_operator_delete) }, // operator delete(void*)
    { "_ZdaPv", reinterpret_cast<void*>(app_operator_delete_array) }, // operator delete[](void*)
    { "_ZdlPvj", reinterpret_cast<void*>(app_operator_delete_sized) }, // operator delete(void*, unsigned int)
    { "_ZdaPvj", reinterpret_cast<void*>(app_operator_delete_array_sized) }, // operator delete[](void*, unsigned int)
    { "heap_caps_malloc", reinterpret_cast<void*>(app_heap_caps_malloc) },
    { "heap_caps_calloc", reinterpret_cast<void*>(app_heap_caps_calloc) },
    { "heap_caps_aligned_alloc", reinterpret_cast<void*>(app_heap_caps_aligned_alloc) },
    { "heap_caps_free", reinterpret_cast<void*>(app_heap_caps_free) },
    { "open", reinterpret_cast<void*>(app_open) },
    { "close", reinterpret_cast<void*>(app_close) },
    { "fopen", reinterpret_cast<void*>(app_fopen) },
    { "fdopen", reinterpret_cast<void*>(app_fdopen) },
    { "tmpfile", reinterpret_cast<void*>(app_tmpfile) },
    { "freopen", reinterpret_cast<void*>(app_freopen) },
    { "fclose", reinterpret_cast<void*>(app_fclose) },
    { "opendir", reinterpret_cast<void*>(app_opendir) },
    { "closedir", reinterpret_cast<void*>(app_closedir) },
    { "xTaskCreate", reinterpret_cast<void*>(app_xTaskCreate) },
    { "xTaskCreatePinnedToCore", reinterpret_cast<void*>(app_xTaskCreatePinnedToCore) },
    { "xTaskCreateStatic", reinterpret_cast<void*>(app_xTaskCreateStatic) },
    { "xTaskCreateStaticPinnedToCore", reinterpret_cast<void*>(app_xTaskCreateStaticPinnedToCore) },
    { "xTaskCreateWithCaps", reinterpret_cast<void*>(app_xTaskCreateWithCaps) },
    { "xTaskCreatePinnedToCoreWithCaps", reinterpret_cast<void*>(app_xTaskCreatePinnedToCoreWithCaps) },
    { "vTaskDelete", reinterpret_cast<void*>(app_vTaskDelete) },
    { "vTaskDeleteWithCaps", reinterpret_cast<void*>(app_vTaskDeleteWithCaps) },
    { "xTimerCreate", reinterpret_cast<void*>(app_xTimerCreate) },
#if tskKERNEL_VERSION_MAJOR >= 11
    { "xTimerGenericCommandFromTask", reinterpret_cast<void*>(app_timer_command) },
#else
    { "xTimerGenericCommand", reinterpret_cast<void*>(app_timer_command) },
#endif
    { "pthread_create", reinterpret_cast<void*>(app_pthread_create) },
    { "pthread_exit", reinterpret_cast<void*>(app_pthread_exit) },
    { "pthread_self", reinterpret_cast<void*>(app_pthread_self) },
    { "pthread_key_create", reinterpret_cast<void*>(app_pthread_key_create) },
    { "pthread_key_delete", reinterpret_cast<void*>(app_pthread_key_delete) },
    { "abort", reinterpret_cast<void*>(app_abort) },
    { "__assert_func", reinterpret_cast<void*>(app_assert_func) },
    { "__crash", reinterpret_cast<void*>(app_crash) },
    { "__check_failed", reinterpret_cast<void*>(app_check_failed) },
    { "_ZSt17__throw_bad_allocv", reinterpret_cast<void*>(app_throw_bad_alloc) },
    { "_ZSt28__throw_bad_array_new_lengthv", reinterpret_cast<void*>(app_throw_bad_array_new_length) },
    { "_ZSt25__throw_bad_function_callv", reinterpret_cast<void*>(app_throw_bad_function_call) },
    { "_ZSt20__throw_length_errorPKc", reinterpret_cast<void*>(app_throw_length_error) },
    { "_ZSt19__throw_logic_errorPKc", reinterpret_cast<void*>(app_throw_logic_error) },
    { "_ZSt24__throw_out_of_range_fmtPKcz", reinterpret_cast<void*>(app_throw_out_of_range) },
    { "_ZSt20__throw_system_errori", reinterpret_cast<void*>(app_throw_system_error) },
    { "__cxa_pure_virtual", reinterpret_cast<void*>(app_pure_virtual) },
    MODULE_SYMBOL_TERMINATOR
};

}
