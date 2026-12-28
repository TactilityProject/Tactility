// SPDX-License-Identifier: Apache-2.0
#include <app_posix/resources_lock.h>

#include <app/resources.h>

#include <tactility/delay.h>

#include <mutex>

namespace {

// std rather than the kernel's RecursiveMutex, which only FreeRTOS tasks can use
std::recursive_mutex resources_mutex;

thread_local bool is_plain_thread = false;

} // namespace

void app_posix_set_plain_thread() {
    is_plain_thread = true;
}

bool app_posix_is_plain_thread() {
    return is_plain_thread;
}

extern "C" {

void app_resources_lock() {
    if (is_plain_thread) {
        resources_mutex.lock();
        return;
    }
    // The FreeRTOS scheduler doesn't know that a task waits for a std mutex. When the task has a higher priority
    // than the one that holds the mutex, no other task would ever run again.
    while (!resources_mutex.try_lock()) {
        delay_ticks(1);
    }
}

void app_resources_unlock() {
    resources_mutex.unlock();
}

} // extern "C"
