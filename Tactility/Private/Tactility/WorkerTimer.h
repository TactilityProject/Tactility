#pragma once

#include <Tactility/RecursiveMutex.h>
#include <Tactility/Timer.h>

#include <atomic>
#include <functional>
#include <memory>

namespace tt {

/**
 * A periodic timer that runs its callback on the kernel worker task (<tactility/kernel_worker.h>), so a callback that
 * blocks doesn't delay other timers. An interval is skipped while the previous callback is still queued or running.
 * The callback must not access the internal flash.
 */
class WorkerTimer final {

    struct State {
        std::function<void()> callback;
        RecursiveMutex mutex;
        // Guarded by the mutex
        bool stopped = false;
        std::atomic<bool> pending { false };
        // Keeps the state alive while it's queued
        std::shared_ptr<State> queued;
    };

    std::shared_ptr<State> state;
    Timer timer;

    static void queueCallback(const std::shared_ptr<State>& state);
    static void runCallback(void* context);

public:

    WorkerTimer(TickType_t interval, std::function<void()> callback);
    ~WorkerTimer() { stop(); }

    /** Call it once */
    void start() { timer.start(); }

    /**
     * Stops for good and waits for a callback that is running, unless it's called by the callback.
     * Don't hold a lock that the callback waits for.
     */
    void stop();
};

}
