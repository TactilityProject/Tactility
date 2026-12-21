#include "doctest.h"

#include <tactility/delay.h>
#include <tactility/kernel_worker.h>

#include <atomic>

namespace {

struct Recorder {
    int order[4] = {};
    std::atomic<int> count { 0 };
    std::atomic<bool> on_worker { true };
};

struct Job {
    Recorder* recorder;
    int id;
};

void record(void* context) {
    auto* job = static_cast<Job*>(context);
    if (!kernel_worker_is_current()) {
        job->recorder->on_worker = false;
    }
    if (job->id == 0) {
        // The later jobs wait until this one has finished
        delay_millis(5);
    }
    job->recorder->order[job->recorder->count.load()] = job->id;
    job->recorder->count.fetch_add(1);
}

bool wait_for(const std::atomic<int>& count, int expected) {
    for (int i = 0; i < 1000 && count.load() != expected; i++) {
        delay_millis(1);
    }
    return count.load() == expected;
}

} // namespace

TEST_CASE("kernel_worker runs the queued work on its own task, in the order it was queued") {
    Recorder recorder;
    Job jobs[4] = { { &recorder, 0 }, { &recorder, 1 }, { &recorder, 2 }, { &recorder, 3 } };
    for (auto& job : jobs) {
        REQUIRE_EQ(kernel_worker_queue(record, &job), ERROR_NONE);
    }
    REQUIRE(wait_for(recorder.count, 4));

    CHECK(recorder.on_worker);
    CHECK_FALSE(kernel_worker_is_current());
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(recorder.order[i], i);
    }
}
