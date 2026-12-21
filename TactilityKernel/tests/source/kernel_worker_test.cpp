#include "doctest.h"

#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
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

namespace {

Device worker_parent = { .name = "kernel_worker_parent" };
Device worker_child = { .name = "kernel_worker_child", .parent = &worker_parent };
error_t worker_child_start_result = ERROR_UNDEFINED;
error_t worker_child_stop_result = ERROR_UNDEFINED;

int worker_child_start(Device*) { return ERROR_NONE; }
int worker_child_stop(Device*) { return ERROR_NONE; }

int worker_parent_start(Device*) {
    worker_child_start_result = device_construct_add_start(&worker_child, "kernel_worker,child");
    return ERROR_NONE;
}

int worker_parent_stop(Device*) {
    worker_child_stop_result = device_stop_remove_destruct(&worker_child);
    return ERROR_NONE;
}

Driver worker_parent_driver = {
    .name = "kernel_worker_parent", .compatible = (const char*[]) { "kernel_worker,parent", nullptr },
    .start_device = worker_parent_start, .stop_device = worker_parent_stop, .api = nullptr, .device_type = nullptr, .internal = nullptr
};

Driver worker_child_driver = {
    .name = "kernel_worker_child", .compatible = (const char*[]) { "kernel_worker,child", nullptr },
    .start_device = worker_child_start, .stop_device = worker_child_stop, .api = nullptr, .device_type = nullptr, .internal = nullptr
};

} // namespace

TEST_CASE("a driver callback on the kernel worker starts and stops a child device directly") {
    REQUIRE_EQ(driver_construct_add(&worker_parent_driver), ERROR_NONE);
    REQUIRE_EQ(driver_construct_add(&worker_child_driver), ERROR_NONE);
    REQUIRE_EQ(device_construct(&worker_parent), ERROR_NONE);
    REQUIRE_EQ(device_add(&worker_parent), ERROR_NONE);
    device_set_driver(&worker_parent, &worker_parent_driver);

    struct Steps {
        std::atomic<int> count { 0 };
        error_t start = ERROR_UNDEFINED;
        error_t stop = ERROR_UNDEFINED;
    } steps;
    REQUIRE_EQ(kernel_worker_queue([](void* context) {
        auto* steps = static_cast<Steps*>(context);
        steps->start = device_start(&worker_parent);
        steps->stop = device_stop(&worker_parent);
        steps->count = 1;
    }, &steps), ERROR_NONE);
    REQUIRE(wait_for(steps.count, 1));

    CHECK_EQ(steps.start, ERROR_NONE);
    CHECK_EQ(worker_child_start_result, ERROR_NONE);
    CHECK_EQ(worker_child_stop_result, ERROR_NONE);
    CHECK_EQ(steps.stop, ERROR_NONE);

    CHECK_EQ(device_remove(&worker_parent), ERROR_NONE);
    CHECK_EQ(device_destruct(&worker_parent), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&worker_child_driver), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&worker_parent_driver), ERROR_NONE);
}
