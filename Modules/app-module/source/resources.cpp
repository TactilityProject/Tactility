// SPDX-License-Identifier: Apache-2.0
#include <app/resources.h>
#include <app/private/resources.h>
#include <app/private/scheduler.h>
#include <app/scheduler.h>

#include <tactility/Memory.hpp>

#include <tactility/check.h>
#include <tactility/delay.h>
#include <tactility/freertos/timers.h>
#include <tactility/log.h>

#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

constexpr auto* TAG = "app_resources";

namespace {

constexpr uint32_t TASK_POLL_INTERVAL_MS = 10;

struct Tracker {
    CodeRange code;
    // Whether allocations, files and directories are tracked
    bool cleanup;
    std::unordered_set<void*> allocations;
    std::unordered_set<int> fds;
    std::unordered_set<FILE*> files;
    std::unordered_set<DIR*> dirs;
    struct Task {
        AppResourceTaskDelete delete_task;
        AppResourceTaskJoin join_task;
    };
    std::unordered_map<void*, Task> tasks;
    std::unordered_set<TimerHandle_t> timers;
    // Set by app_resources_release_tasks(): no task can start or be created anymore
    bool tasks_released = false;
    size_t deleted_task_count = 0;
};

// std rather than the kernel's Mutex: tasks an app created with pthread_create() aren't FreeRTOS tasks on the simulator.
// Recursive, since app_resources_create_task() holds it while the platform creates a task.
std::recursive_mutex registry_mutex;
std::unordered_map<AppInstanceId, Tracker*> registry;
// Lets every hook return without locking while no app tracks its resources
std::atomic<int> registry_size { 0 };
// The same for the hooks that only apply to trackers with `cleanup`, which include every allocation
std::atomic<int> cleanup_count { 0 };

// Set by app_resources_enter_thread(). Only read once registry_size is non-zero, as thread_local can't be read before the scheduler starts on ESP32.
thread_local AppInstanceId thread_owner = 0;

// Number of AppTrackingPause instances of the thread
thread_local uint32_t pause_depth = 0;

AppInstanceId thread_app() {
    return thread_owner != 0 ? thread_owner : app_scheduler_current_app_id();
}

AppInstanceId current_owner() {
    return pause_depth != 0 ? 0 : thread_app();
}

/** @return the tracker of @a app_instance_id if it still accepts tasks, nullptr otherwise. Requires registry_mutex. */
Tracker* find_tracker_accepting_tasks(AppInstanceId app_instance_id) {
    auto iterator = registry.find(app_instance_id);
    return iterator != registry.end() && !iterator->second->tasks_released ? iterator->second : nullptr;
}

/** Runs @a action on the tracker of @a app_instance_id if it has `cleanup`, under registry_mutex. */
template<typename Action>
void with_cleanup_tracker(AppInstanceId app_instance_id, Action action) {
    std::lock_guard lock(registry_mutex);
    auto iterator = registry.find(app_instance_id);
    if (iterator != registry.end() && iterator->second->cleanup) {
        action(*iterator->second);
    }
}

template<typename Action>
void track(Action action) {
    if (cleanup_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    if (const AppInstanceId app_instance_id = current_owner(); app_instance_id != 0) {
        with_cleanup_tracker(app_instance_id, action);
    }
}

/** Also applies while tracking is paused, as releasing twice what isn't there anymore is worse than not tracking it. */
template<typename Action>
void untrack(Action action) {
    if (cleanup_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    if (const AppInstanceId app_instance_id = thread_app(); app_instance_id != 0) {
        with_cleanup_tracker(app_instance_id, action);
    }
}

size_t task_count(AppInstanceId app_instance_id) {
    std::lock_guard lock(registry_mutex);
    auto iterator = registry.find(app_instance_id);
    return iterator != registry.end() ? iterator->second->tasks.size() : 0;
}

} // namespace

AppTrackingPause::AppTrackingPause() {
    pause_depth++;
}

AppTrackingPause::~AppTrackingPause() {
    pause_depth--;
}

bool app_tracking_is_paused() {
    return pause_depth != 0;
}

error_t app_resources_register(AppInstanceId app_instance_id, const CodeRange& code, bool cleanup) {
    auto* tracker = tt::newObject<Tracker>();
    if (tracker == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    tracker->code = code;
    tracker->cleanup = cleanup;
    std::lock_guard lock(registry_mutex);
    registry[app_instance_id] = tracker;
    registry_size.fetch_add(1, std::memory_order_release);
    cleanup_count.fetch_add(cleanup ? 1 : 0, std::memory_order_release);
    return ERROR_NONE;
}

void app_resources_release_tasks(AppInstanceId app_instance_id, uint32_t grace_ms) {
    for (uint32_t waited = 0; waited < grace_ms && task_count(app_instance_id) > 0; waited += TASK_POLL_INTERVAL_MS) {
        delay_millis(TASK_POLL_INTERVAL_MS);
    }

    std::vector<std::pair<void*, AppResourceTaskJoin>> joins;
    {
        std::lock_guard lock(registry_mutex);
        auto iterator = registry.find(app_instance_id);
        if (iterator == registry.end()) {
            return;
        }
        Tracker* tracker = iterator->second;
        tracker->tasks_released = true;
        // Deleted while holding the lock, so none of them can be stopped halfway through a tracker call
        for (auto& [handle, task] : tracker->tasks) {
            task.delete_task(handle);
            if (task.join_task != nullptr) {
                joins.emplace_back(handle, task.join_task);
            }
        }
        tracker->deleted_task_count = tracker->tasks.size();
        tracker->tasks.clear();
    }

    // Outside the lock: a task that is ending may still make tracker calls
    for (auto& [handle, join_task] : joins) {
        join_task(handle);
    }

    thread_owner = app_instance_id;
}

void app_resources_stop_timers(AppInstanceId app_instance_id) {
    {
        std::lock_guard lock(registry_mutex);
        auto iterator = registry.find(app_instance_id);
        if (iterator == registry.end() || iterator->second->timers.empty()) {
            return;
        }
        for (TimerHandle_t timer : iterator->second->timers) {
            xTimerStop(timer, portMAX_DELAY);
        }
    }
    // The timer task runs this after the commands above, and after a callback that is running
    std::atomic<bool> reached { false };
    check(xTimerPendFunctionCall([](void* context, uint32_t) { static_cast<std::atomic<bool>*>(context)->store(true); }, &reached, 0, portMAX_DELAY) == pdPASS);
    while (!reached) {
        delay_ticks(1);
    }
}

void app_resources_release(AppInstanceId app_instance_id) {
    Tracker* tracker;
    {
        std::lock_guard lock(registry_mutex);
        auto iterator = registry.find(app_instance_id);
        if (iterator == registry.end()) {
            return;
        }
        tracker = iterator->second;
        registry.erase(iterator);
        registry_size.fetch_sub(1, std::memory_order_release);
        cleanup_count.fetch_sub(tracker->cleanup ? 1 : 0, std::memory_order_release);
    }
    thread_owner = 0;

    for (TimerHandle_t timer : tracker->timers) {
        xTimerDelete(timer, portMAX_DELAY);
    }
    for (FILE* file : tracker->files) {
        fclose(file);
    }
    for (DIR* dir : tracker->dirs) {
        closedir(dir);
    }
    for (int fd : tracker->fds) {
        close(fd);
    }
    for (void* ptr : tracker->allocations) {
        free(ptr);
    }

    if (tracker->deleted_task_count != 0 || !tracker->timers.empty() || !tracker->files.empty() || !tracker->dirs.empty() || !tracker->fds.empty() || !tracker->allocations.empty()) {
        LOG_W(TAG, "[instance %lu] Released %u tasks, %u timers, %u files, %u directories, %u fds and %u allocations",
            static_cast<unsigned long>(app_instance_id),
            static_cast<unsigned>(tracker->deleted_task_count),
            static_cast<unsigned>(tracker->timers.size()),
            static_cast<unsigned>(tracker->files.size()),
            static_cast<unsigned>(tracker->dirs.size()),
            static_cast<unsigned>(tracker->fds.size()),
            static_cast<unsigned>(tracker->allocations.size()));
    }

    tt::deleteObject(tracker);
}

extern "C" {

AppInstanceId app_resources_current_app(void) {
    if (registry_size.load(std::memory_order_acquire) == 0) {
        return 0;
    }
    const AppInstanceId app_instance_id = current_owner();
    if (app_instance_id == 0) {
        return 0;
    }
    std::lock_guard lock(registry_mutex);
    return registry.contains(app_instance_id) ? app_instance_id : 0;
}

AppInstanceId app_resources_owner_of(const void* code) {
    if (registry_size.load(std::memory_order_acquire) == 0) {
        return 0;
    }
    std::lock_guard lock(registry_mutex);
    // Instances of the same app can share their code
    auto current = registry.find(thread_app());
    if (current != registry.end() && code_range_contains(&current->second->code, code)) {
        return current->first;
    }
    for (const auto& [app_instance_id, tracker] : registry) {
        if (code_range_contains(&tracker->code, code)) {
            return app_instance_id;
        }
    }
    return 0;
}

bool app_resources_enter_task(AppInstanceId app_instance_id) {
    std::lock_guard lock(registry_mutex);
    if (find_tracker_accepting_tasks(app_instance_id) == nullptr) {
        return false;
    }
    app_scheduler_set_current_app_id(app_instance_id);
    return true;
}

bool app_resources_enter_thread(AppInstanceId app_instance_id) {
    std::lock_guard lock(registry_mutex);
    if (find_tracker_accepting_tasks(app_instance_id) == nullptr) {
        return false;
    }
    thread_owner = app_instance_id;
    return true;
}

void app_resources_track_alloc(void* ptr) {
    track([ptr](Tracker& tracker) { tracker.allocations.insert(ptr); });
}

void app_resources_untrack_alloc(void* ptr) {
    untrack([ptr](Tracker& tracker) { tracker.allocations.erase(ptr); });
}

void app_resources_track_fd(int fd) {
    track([fd](Tracker& tracker) { tracker.fds.insert(fd); });
}

void app_resources_untrack_fd(int fd) {
    untrack([fd](Tracker& tracker) { tracker.fds.erase(fd); });
}

void app_resources_track_file(FILE* file) {
    track([file](Tracker& tracker) { tracker.files.insert(file); });
}

void app_resources_untrack_file(FILE* file) {
    untrack([file](Tracker& tracker) { tracker.files.erase(file); });
}

void app_resources_track_dir(DIR* dir) {
    track([dir](Tracker& tracker) { tracker.dirs.insert(dir); });
}

void app_resources_untrack_dir(DIR* dir) {
    untrack([dir](Tracker& tracker) { tracker.dirs.erase(dir); });
}

bool app_resources_create_task(AppInstanceId app_instance_id, AppResourceTaskCreate create, void* context, AppResourceTaskDelete delete_task, AppResourceTaskJoin join_task) {
    std::lock_guard lock(registry_mutex);
    Tracker* tracker = find_tracker_accepting_tasks(app_instance_id);
    if (tracker == nullptr) {
        return false;
    }
    void* handle = nullptr;
    if (!create(context, &handle)) {
        return false;
    }
    tracker->tasks[handle] = { delete_task, join_task };
    return true;
}

void app_resources_untrack_task(void* handle) {
    if (registry_size.load(std::memory_order_acquire) == 0) {
        return;
    }
    // Any task can end another one, so it isn't necessarily one of the caller's own app
    std::lock_guard lock(registry_mutex);
    for (auto& [app_instance_id, tracker] : registry) {
        tracker->tasks.erase(handle);
    }
}

void app_resources_track_timer(AppInstanceId app_instance_id, void* handle) {
    std::lock_guard lock(registry_mutex);
    auto iterator = registry.find(app_instance_id);
    if (iterator != registry.end()) {
        iterator->second->timers.insert(static_cast<TimerHandle_t>(handle));
    }
}

void app_resources_untrack_timer(void* handle) {
    std::lock_guard lock(registry_mutex);
    for (auto& [app_instance_id, tracker] : registry) {
        tracker->timers.erase(static_cast<TimerHandle_t>(handle));
    }
}

} // extern "C"
