#include <Tactility/WorkerTimer.h>

#include <tactility/kernel_worker.h>

#include <utility>

namespace tt {

WorkerTimer::WorkerTimer(TickType_t interval, std::function<void()> callback) :
    state(std::make_shared<State>()),
    timer(Timer::Type::Periodic, interval, [state = state] { queueCallback(state); })
{
    state->callback = std::move(callback);
}

void WorkerTimer::queueCallback(const std::shared_ptr<State>& state) {
    if (state->pending.exchange(true)) {
        return;
    }
    state->queued = state;
    if (kernel_worker_queue(runCallback, state.get()) != ERROR_NONE) {
        state->queued = nullptr;
        state->pending = false;
    }
}

void WorkerTimer::runCallback(void* context) {
    const std::shared_ptr<State> state = std::move(static_cast<State*>(context)->queued);
    state->mutex.lock();
    if (!state->stopped) {
        state->callback();
    }
    state->mutex.unlock();
    state->pending = false;
}

void WorkerTimer::stop() {
    timer.stop();
    state->mutex.lock();
    state->stopped = true;
    state->mutex.unlock();
}

}
