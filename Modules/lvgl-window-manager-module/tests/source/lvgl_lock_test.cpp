#include "doctest.h"

#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/module.h>
#include <tactility/time.h>

#include <atomic>

extern "C" {
extern Module lvgl_module;
}

namespace {

void start_lvgl() {
    lvgl_module_configure({
        .on_start = nullptr,
        .on_stop = nullptr,
        .task_priority = THREAD_PRIORITY_NORMAL,
        .task_stack_size = 16384,
    });
    REQUIRE_EQ(lvgl_module.start(), ERROR_NONE);
}

struct OtherTask {
    std::atomic<bool> locked { false };
    std::atomic<bool> release { false };
};

int32_t hold_lock(void* context) {
    auto* other = static_cast<OtherTask*>(context);
    lvgl_lock();
    other->locked = true;
    while (!other->release) {
        delay_millis(1);
    }
    lvgl_unlock();
    return 0;
}

} // namespace

TEST_CASE("trying to lock LVGL only succeeds while it runs") {
    start_lvgl();
    CHECK(lvgl_try_lock(portMAX_DELAY));
    lvgl_unlock();
    CHECK_EQ(lvgl_module.stop(), ERROR_NONE);
    CHECK_FALSE(lvgl_try_lock(0));

    start_lvgl();
    CHECK(lvgl_try_lock(portMAX_DELAY));
    lvgl_unlock();
    CHECK_EQ(lvgl_module.stop(), ERROR_NONE);
}

TEST_CASE("the LVGL lock can be held while LVGL stops and starts") {
    lvgl_lock();
    lvgl_unlock();

    start_lvgl();
    OtherTask other;
    Thread* thread = thread_alloc_full("lock", 4096, hold_lock, &other, -1);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    while (!other.locked) {
        delay_millis(1);
    }

    const auto start = get_millis();
    CHECK_FALSE(lvgl_try_lock(0));
    CHECK_LT(get_millis() - start, 50);
    CHECK_FALSE(lvgl_try_lock(pdMS_TO_TICKS(20)));

    other.release = true;
    CHECK_EQ(lvgl_module.stop(), ERROR_NONE);
    CHECK_EQ(thread_join(thread, portMAX_DELAY, 1), ERROR_NONE);
    thread_free(thread);
}
