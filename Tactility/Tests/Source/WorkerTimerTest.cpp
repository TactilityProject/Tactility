#include "doctest.h"

#include <Tactility/WorkerTimer.h>

#include <tactility/kernel_worker.h>

#include <atomic>

using tt::Timer;
using tt::WorkerTimer;

TEST_CASE("a worker timer runs its callback on the kernel worker") {
    std::atomic<int> count { 0 };
    std::atomic<bool> onWorker { true };
    WorkerTimer timer(pdMS_TO_TICKS(10), [&] {
        onWorker = onWorker && kernel_worker_is_current();
        count++;
    });
    timer.start();
    for (int i = 0; i < 200 && count < 2; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    timer.stop();
    const int stopped = count;
    CHECK(stopped >= 2);
    CHECK(onWorker);
    vTaskDelay(pdMS_TO_TICKS(50));
    CHECK_EQ(count, stopped);
}

TEST_CASE("a worker timer that blocks doesn't delay other timers, and stop waits for it") {
    std::atomic<bool> started { false };
    std::atomic<bool> release { false };
    std::atomic<bool> finished { false };
    std::atomic<int> ticks { 0 };
    WorkerTimer blocking(pdMS_TO_TICKS(10), [&] {
        started = true;
        while (!release) {
            vTaskDelay(1);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        finished = true;
    });
    Timer other(Timer::Type::Periodic, pdMS_TO_TICKS(10), [&] { ticks++; });
    blocking.start();
    for (int i = 0; i < 200 && !started; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    CHECK(started);
    other.start();
    for (int i = 0; i < 200 && ticks < 3; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    CHECK(ticks >= 3);
    other.stop();
    release = true;
    blocking.stop();
    CHECK(finished);
}

TEST_CASE("a worker timer can be destroyed while its callback is queued") {
    std::atomic<bool> started { false };
    std::atomic<bool> release { false };
    struct Job {
        std::atomic<bool>& started;
        std::atomic<bool>& release;
    } job { started, release };
    REQUIRE_EQ(kernel_worker_queue([](void* context) {
        auto* job = static_cast<Job*>(context);
        job->started = true;
        while (!job->release) {
            vTaskDelay(1);
        }
    }, &job), ERROR_NONE);
    while (!started) {
        vTaskDelay(1);
    }
    bool called = false;
    {
        WorkerTimer timer(pdMS_TO_TICKS(5), [&called] { called = true; });
        timer.start();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    release = true;
    std::atomic<bool> done { false };
    REQUIRE_EQ(kernel_worker_queue([](void* context) { *static_cast<std::atomic<bool>*>(context) = true; }, &done), ERROR_NONE);
    while (!done) {
        vTaskDelay(1);
    }
    CHECK_FALSE(called);
}
