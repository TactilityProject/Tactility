// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/private/resources.h>
#include <app/private/scheduler.h>
#include <app/resources.h>
#include <app/scheduler.h>

#include <tactility/delay.h>

#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <climits>
#include <cstdlib>

namespace {

// Far above any id the ledger hands out during these tests
constexpr AppInstanceId TRACKED_ID = 0x7FFF0001;
constexpr uint32_t GRACE_MS = 200;

std::atomic<int> deleted_tasks { 0 };

bool delete_task(void* handle, bool) {
    deleted_tasks++;
    vTaskDelete(static_cast<TaskHandle_t>(handle));
    return true;
}

// How often delete_locked_task() refuses to delete a task that isn't forced to end
int refusal_count = 0;
bool was_forced = false;

bool delete_locked_task(void* handle, bool force) {
    if (!force && refusal_count > 0) {
        refusal_count--;
        return false;
    }
    was_forced = force;
    return delete_task(handle, force);
}

bool is_open(int fd) {
    return fcntl(fd, F_GETFD) != -1;
}

struct TaskParameters {
    AppInstanceId app_instance_id;
    bool ends_by_itself;
    UBaseType_t priority = 1;
};

void task_main(void* context) {
    auto* parameters = static_cast<TaskParameters*>(context);
    app_resources_enter_task(parameters->app_instance_id);
    if (parameters->ends_by_itself) {
        app_resources_untrack_task(xTaskGetCurrentTaskHandle());
        vTaskDelete(nullptr);
    }
    while (true) {
        delay_millis(10);
    }
}

bool create_task(void* context, void** out_handle) {
    TaskHandle_t handle = nullptr;
    const auto* parameters = static_cast<const TaskParameters*>(context);
    if (xTaskCreate(task_main, "resources_test", 4096, context, parameters->priority, &handle) != pdPASS) {
        return false;
    }
    *out_handle = handle;
    return true;
}

} // namespace

TEST_CASE("app resources: nothing is tracked without a registered instance") {
    app_scheduler_set_current_app_id(TRACKED_ID);
    CHECK_EQ(app_resources_current_app(), 0);
    const int fd = open("/dev/null", O_RDONLY);
    app_resources_track_fd(fd);
    app_scheduler_set_current_app_id(0);

    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    app_resources_release(TRACKED_ID);
    CHECK(is_open(fd));
    close(fd);
}

TEST_CASE("app resources: release closes and frees what is still tracked") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(TRACKED_ID);
    CHECK_EQ(app_resources_current_app(), TRACKED_ID);

    const int leaked_fd = open("/dev/null", O_RDONLY);
    const int closed_fd = open("/dev/null", O_RDONLY);
    REQUIRE_NE(leaked_fd, -1);
    REQUIRE_NE(closed_fd, -1);
    app_resources_track_fd(leaked_fd);
    app_resources_track_fd(closed_fd);
    app_resources_untrack_fd(closed_fd);

    FILE* file = fopen("/dev/null", "r");
    REQUIRE_NE(file, nullptr);
    app_resources_track_file(file);
    const int file_fd = fileno(file);

    DIR* dir = opendir("/");
    REQUIRE_NE(dir, nullptr);
    app_resources_track_dir(dir);
    const int dir_fd = dirfd(dir);

    app_resources_track_alloc(malloc(16));

    app_scheduler_set_current_app_id(0);
    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    app_resources_release(TRACKED_ID);

    CHECK_FALSE(is_open(leaked_fd));
    CHECK_FALSE(is_open(file_fd));
    CHECK_FALSE(is_open(dir_fd));
    CHECK(is_open(closed_fd));
    close(closed_fd);

    CHECK_FALSE(app_resources_enter_task(TRACKED_ID));
}

TEST_CASE("app resources: calls count for the app that was set for the thread") {
    constexpr AppInstanceId OTHER_ID = TRACKED_ID + 1;
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    REQUIRE_EQ(app_resources_register(OTHER_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(OTHER_ID);
    const int own_fd = open("/dev/null", O_RDONLY);
    const int fd = open("/dev/null", O_RDONLY);
    app_resources_track_fd(own_fd);

    CHECK_EQ(app_resources_set_thread_app(TRACKED_ID), 0);
    CHECK_EQ(app_resources_current_app(), TRACKED_ID);
    app_resources_track_fd(fd);
    CHECK_EQ(app_resources_set_thread_app(0), TRACKED_ID);
    CHECK_EQ(app_resources_current_app(), OTHER_ID);

    app_scheduler_set_current_app_id(0);
    app_resources_release_tasks(OTHER_ID, GRACE_MS);
    app_resources_release(OTHER_ID);
    CHECK_FALSE(is_open(own_fd));
    CHECK(is_open(fd));

    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    app_resources_release(TRACKED_ID);
    CHECK_FALSE(is_open(fd));
}

TEST_CASE("app resources: a task that ends within the grace period is not deleted") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(TRACKED_ID);
    deleted_tasks = 0;
    TaskParameters parameters { TRACKED_ID, true };
    CHECK(app_resources_create_task(TRACKED_ID, create_task, &parameters, delete_task, nullptr));
    app_scheduler_set_current_app_id(0);

    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    app_resources_release(TRACKED_ID);
    CHECK_EQ(deleted_tasks.load(), 0);
}

TEST_CASE("app resources: a task with a higher priority can start while it is created") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(TRACKED_ID);
    deleted_tasks = 0;
    TaskParameters parameters { TRACKED_ID, true, uxTaskPriorityGet(nullptr) + 1 };
    CHECK(app_resources_create_task(TRACKED_ID, create_task, &parameters, delete_task, nullptr));
    app_scheduler_set_current_app_id(0);

    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    app_resources_release(TRACKED_ID);
    CHECK_EQ(deleted_tasks.load(), 0);
}

TEST_CASE("app resources: a task still running after the grace period is deleted") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(TRACKED_ID);
    deleted_tasks = 0;
    TaskParameters parameters { TRACKED_ID, false };
    CHECK(app_resources_create_task(TRACKED_ID, create_task, &parameters, delete_task, nullptr));
    app_scheduler_set_current_app_id(0);

    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    app_resources_release(TRACKED_ID);
    CHECK_EQ(deleted_tasks.load(), 1);
}

TEST_CASE("app resources: a task that holds a mutex is deleted later") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(TRACKED_ID);
    deleted_tasks = 0;
    TaskParameters parameters { TRACKED_ID, false };
    CHECK(app_resources_create_task(TRACKED_ID, create_task, &parameters, delete_locked_task, nullptr));
    app_scheduler_set_current_app_id(0);

    bool is_forced = false;
    SUBCASE("when it released the mutex") {
        refusal_count = 5;
    }
    SUBCASE("when it doesn't release the mutex in time") {
        refusal_count = INT_MAX;
        is_forced = true;
    }
    app_resources_release_tasks(TRACKED_ID, 0);
    app_resources_release(TRACKED_ID);
    CHECK_EQ(deleted_tasks.load(), 1);
    CHECK_EQ(was_forced, is_forced);
}

TEST_CASE("app resources: what is freed and closed between the two phases is not released again") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_scheduler_set_current_app_id(TRACKED_ID);
    void* memory = malloc(16);
    app_resources_track_alloc(memory);
    const int fd = open("/dev/null", O_RDONLY);
    app_resources_track_fd(fd);
    app_scheduler_set_current_app_id(0);

    app_resources_release_tasks(TRACKED_ID, GRACE_MS);
    CHECK_FALSE(app_resources_enter_task(TRACKED_ID));

    // As the binary's static destructors do while it's unloaded
    app_resources_untrack_alloc(memory);
    free(memory);
    app_resources_untrack_fd(fd);
    close(fd);
    const int reused_fd = open("/dev/null", O_RDONLY);
    REQUIRE_EQ(reused_fd, fd);

    app_resources_release(TRACKED_ID);
    CHECK(is_open(reused_fd));
    close(reused_fd);
}

TEST_CASE("app resources: stopped timers can't be started again, and stay valid until the release") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, false), ERROR_NONE);
    std::atomic<int> calls { 0 };
    const auto count = [](TimerHandle_t timer) { ++*static_cast<std::atomic<int>*>(pvTimerGetTimerID(timer)); };
    TimerHandle_t deleted = xTimerCreate("deleted", 1, pdTRUE, &calls, count);
    TimerHandle_t timer = xTimerCreate("timer", 1, pdTRUE, &calls, count);
    app_resources_track_timer(TRACKED_ID, deleted);
    app_resources_track_timer(TRACKED_ID, timer);
    CHECK_EQ(app_resources_send_timer_command(deleted, tmrCOMMAND_DELETE, 0, portMAX_DELAY), pdPASS);
    CHECK_EQ(app_resources_send_timer_command(timer, tmrCOMMAND_START, xTaskGetTickCount(), portMAX_DELAY), pdPASS);
    delay_millis(20);
    CHECK_GT(calls, 0);

    app_resources_stop_timers(TRACKED_ID);
    const int calls_before = calls;
    CHECK_EQ(app_resources_send_timer_command(timer, tmrCOMMAND_RESET, xTaskGetTickCount(), portMAX_DELAY), pdFAIL);
    CHECK_EQ(app_resources_send_timer_command(timer, tmrCOMMAND_CHANGE_PERIOD, 1, portMAX_DELAY), pdFAIL);
    CHECK_EQ(app_resources_send_timer_command(timer, tmrCOMMAND_DELETE, 0, portMAX_DELAY), pdPASS);
    delay_millis(20);
    CHECK_EQ(calls, calls_before);
    CHECK_EQ(xTimerIsTimerActive(timer), pdFALSE);

    app_resources_release_tasks(TRACKED_ID, 0);
    app_resources_release(TRACKED_ID);
}

TEST_CASE("app resources: stopping the timers waits for a callback that deleted its timer") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, false), ERROR_NONE);
    static std::atomic<bool> deleted;
    static std::atomic<bool> finished;
    deleted = false;
    finished = false;
    TimerHandle_t timer = xTimerCreate("timer", 1, pdFALSE, nullptr, [](TimerHandle_t handle) {
        deleted = app_resources_send_timer_command(handle, tmrCOMMAND_DELETE, 0, portMAX_DELAY) == pdPASS;
        delay_millis(50);
        finished = true;
    });
    app_resources_track_timer(TRACKED_ID, timer);
    CHECK_EQ(app_resources_send_timer_command(timer, tmrCOMMAND_START, xTaskGetTickCount(), portMAX_DELAY), pdPASS);
    for (int waited = 0; !deleted && waited < 2000; waited++) {
        delay_millis(1);
    }
    app_resources_stop_timers(TRACKED_ID);
    CHECK(finished);
    app_resources_release_tasks(TRACKED_ID, 0);
    app_resources_release(TRACKED_ID);
}

TEST_CASE("app resources: a timer whose deletion failed stays tracked") {
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, false), ERROR_NONE);
    static std::atomic<int> calls;
    static std::atomic<int> result;
    calls = 0;
    result = -1;
    TimerHandle_t timer = xTimerCreate("timer", 2, pdTRUE, nullptr, [](TimerHandle_t) { calls++; });
    app_resources_track_timer(TRACKED_ID, timer);
    CHECK_EQ(app_resources_send_timer_command(timer, tmrCOMMAND_START, xTaskGetTickCount(), portMAX_DELAY), pdPASS);
    // On the timer task, which fills its own queue
    xTimerPendFunctionCall([](void* handle, uint32_t) {
        while (xTimerPendFunctionCall([](void*, uint32_t) {}, nullptr, 0, 0) == pdPASS) {
        }
        result = app_resources_send_timer_command(handle, tmrCOMMAND_DELETE, 0, portMAX_DELAY);
    }, timer, 0, portMAX_DELAY);
    for (int waited = 0; result < 0 && waited < 2000; waited++) {
        delay_millis(1);
    }
    CHECK_EQ(result, pdFAIL);
    app_resources_stop_timers(TRACKED_ID);
    const int calls_before = calls;
    delay_millis(20);
    CHECK_EQ(calls, calls_before);
    app_resources_release_tasks(TRACKED_ID, 0);
    app_resources_release(TRACKED_ID);
}
