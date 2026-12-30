// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <app/private/resources.h>
#include <app/resources.h>

#include <tactility/delay.h>
#include <tactility/freertos/task.h>

TEST_CASE("the thread of a task that ended doesn't wait for the resources lock") {
    // Far above any id the ledger hands out. Resources are only tracked while an app is registered.
    constexpr AppInstanceId TRACKED_ID = 0x7FFF0002;
    REQUIRE_EQ(app_resources_register(TRACKED_ID, {}, true), ERROR_NONE);
    app_resources_lock();
    for (int i = 0; i < 10; i++) {
        const auto end = [](void*) { vTaskDelete(nullptr); };
        REQUIRE_EQ(xTaskCreate(end, "end", 4096, nullptr, uxTaskPriorityGet(nullptr) + 1, nullptr), pdPASS);
        // Lets the idle task join the thread
        delay_millis(10);
    }
    app_resources_unlock();
    app_resources_release(TRACKED_ID);
}
