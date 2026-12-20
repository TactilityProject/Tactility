// SPDX-License-Identifier: Apache-2.0
#include <tactility/posix_dbus.h>

#include <tactility/check.h>
#include <tactility/freertos/semphr.h>

#include <atomic>

namespace {

std::atomic<SemaphoreHandle_t> dbus_mutex { nullptr };

// Created without a lock, as a lock is what it guards against
SemaphoreHandle_t get_mutex() {
    SemaphoreHandle_t mutex = dbus_mutex.load();
    if (mutex != nullptr) {
        return mutex;
    }
    SemaphoreHandle_t created = xSemaphoreCreateRecursiveMutex();
    check(created != nullptr);
    if (dbus_mutex.compare_exchange_strong(mutex, created)) {
        return created;
    }
    vSemaphoreDelete(created);
    return mutex;
}

} // namespace

extern "C" {

void posix_dbus_lock(void) {
    xSemaphoreTakeRecursive(get_mutex(), portMAX_DELAY);
}

void posix_dbus_unlock(void) {
    xSemaphoreGiveRecursive(get_mutex());
}

}
