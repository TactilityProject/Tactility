#include "doctest.h"
#include <Tactility/Semaphore.h>
#include <Tactility/Timer.h>

#include <atomic>

using namespace tt;

// stop() only enqueues a command; it doesn't wait for the timer service task to process it or
// finish an in-flight callback. Queuing a pending callback on that same queue and waiting for it
// does, since the service task processes its queue in order.
void waitForTimerServiceIdle(Timer& timer) {
    Semaphore done(1, 0);
    auto markDone = [](void* context, uint32_t) {
        static_cast<Semaphore*>(context)->release();
    };
    REQUIRE(timer.setPendingCallback(markDone, &done, 0, pdMS_TO_TICKS(2000)));
    REQUIRE(done.acquire(pdMS_TO_TICKS(2000)));
}

TEST_CASE("TimerType::Periodic timers can be stopped and restarted") {
    std::atomic<int> counter{0};
    auto* timer = new Timer(Timer::Type::Periodic, 1, [&counter] { counter++; });
    CHECK_EQ(timer->start(), true);
    kernel::delayTicks(10);
    CHECK_EQ(timer->stop(), true);
    waitForTimerServiceIdle(*timer);
    const auto first_run_count = counter.load();

    CHECK_EQ(timer->start(), true);
    kernel::delayTicks(10);
    CHECK_EQ(timer->stop(), true);
    waitForTimerServiceIdle(*timer);
    delete timer;

    CHECK_GT(counter.load(), first_run_count);
}

TEST_CASE("TimerType::Periodic calls the callback periodically") {
    int ticks_to_run = 10;
    std::atomic<int> counter{0};
    auto* timer = new Timer(Timer::Type::Periodic, 1, [&counter] { counter++; });
    CHECK_EQ(timer->start(), true);
    kernel::delayTicks(ticks_to_run);
    CHECK_EQ(timer->stop(), true);
    waitForTimerServiceIdle(*timer);
    delete timer;

    // Exact count isn't guaranteed (scheduling slop around start()/stop()), so this only checks
    // that the callback fired repeatedly, not an exact tick-for-tick match.
    CHECK_GE(counter.load(), ticks_to_run / 2);
}

TEST_CASE("destroying a timer waits for its callback") {
    Semaphore started(1, 0);
    Semaphore gate(1, 0);
    Semaphore deleting(1, 0);
    Semaphore deleted(1, 0);
    auto* timer = new Timer(Timer::Type::Once, 1, [&started, &gate] {
        started.release();
        gate.acquire(portMAX_DELAY);
    });
    CHECK_EQ(timer->start(), true);
    REQUIRE(started.acquire(pdMS_TO_TICKS(2000)));
    Thread worker("deleter", 8192, [timer, &deleting, &deleted] {
        deleting.release();
        delete timer;
        deleted.release();
        return 0;
    });
    worker.start();
    REQUIRE(deleting.acquire(pdMS_TO_TICKS(2000)));
    CHECK_FALSE(deleted.acquire(pdMS_TO_TICKS(20)));
    gate.release();
    CHECK(deleted.acquire(pdMS_TO_TICKS(2000)));
    worker.join();
}

TEST_CASE("the callback of a timer can stop and destroy another timer") {
    Semaphore finished(1, 0);
    std::atomic<int> calls{0};
    auto* other = new Timer(Timer::Type::Periodic, 1, [&calls] { calls++; });
    Timer timer(Timer::Type::Once, 5, [&other, &finished] {
        // Still in the queue when the timer is destroyed, and expired when the timer task handles it
        other->start();
        kernel::delayTicks(5);
        delete other;
        finished.release();
    });
    CHECK_EQ(timer.start(), true);
    REQUIRE(finished.acquire(pdMS_TO_TICKS(2000)));
    const int calls_before = calls;
    kernel::delayTicks(10);
    CHECK_EQ(calls.load(), calls_before);
}

TEST_CASE("a timer that is destroyed while the queue of the timer task is full is deleted later") {
    Semaphore finished(1, 0);
    std::atomic<int> calls{0};
    auto* other = new Timer(Timer::Type::Periodic, 1, [&calls] { calls++; });
    CHECK_EQ(other->start(), true);
    Timer timer(Timer::Type::Once, 5, [&other, &finished] {
        while (other->setPendingCallback([](void*, uint32_t) {}, nullptr, 0, 0)) {
        }
        delete other;
        finished.release();
    });
    CHECK_EQ(timer.start(), true);
    REQUIRE(finished.acquire(pdMS_TO_TICKS(2000)));
    const int calls_before = calls;
    kernel::delayTicks(10);
    // Deletes it
    Timer next(Timer::Type::Once, 1, [] {});
    waitForTimerServiceIdle(next);
    CHECK_EQ(calls.load(), calls_before);
}

TEST_CASE("restarting TimerType::Once timers calls the callback again") {
    std::atomic<int> counter{0};
    auto* timer = new Timer(Timer::Type::Once, 1, [&counter] { counter++; });
    CHECK_EQ(timer->start(), true);
    kernel::delayTicks(10);
    CHECK_EQ(timer->stop(), true);
    CHECK_EQ(timer->start(), true);
    kernel::delayTicks(10);
    CHECK_EQ(timer->stop(), true);
    waitForTimerServiceIdle(*timer);
    delete timer;

    CHECK_EQ(counter.load(), 2);
}
