// SPDX-License-Identifier: Apache-2.0
#include <app/resources.h>

#include <mutex>

static std::recursive_mutex resources_mutex;

extern "C" {

void app_resources_lock() {
    resources_mutex.lock();
}

void app_resources_unlock() {
    resources_mutex.unlock();
}

} // extern "C"
