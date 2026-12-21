#include "doctest.h"

#include <atomic>
#include <initializer_list>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/driver.h>
#include <tactility/drivers/mouse.h>

namespace {

std::atomic<bool> driver_running { false };
std::atomic<bool> in_call { false };
std::atomic<bool> release_call { false };
std::atomic<bool> stopped_during_call { false };

int start(Device*) {
    driver_running = true;
    return ERROR_NONE;
}

int stop(Device*) {
    if (in_call) {
        stopped_during_call = true;
    }
    driver_running = false;
    return ERROR_NONE;
}

error_t read_delta(Device*, int32_t* out_dx, int32_t* out_dy) {
    in_call = true;
    while (!release_call) {
        delay_millis(1);
    }
    *out_dx = driver_running ? 1 : 0;
    *out_dy = 0;
    in_call = false;
    return ERROR_NONE;
}

const MouseApi mouse_api = {
    .button_count = 0,
    .read_delta = read_delta,
    .get_button_pressed = nullptr,
    .read_wheel = nullptr,
};

Driver call_driver = {
    .name = "device_call_test_driver",
    .compatible = (const char*[]) { "device_call_test", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &mouse_api,
    .device_type = &MOUSE_TYPE,
    .internal = nullptr,
};

struct Fixture {
    Device device = { .name = "device_call", .config = nullptr, .parent = nullptr };
    Thread* reader = nullptr;
    int32_t dx = 0;

    Fixture() {
        in_call = false;
        release_call = false;
        stopped_during_call = false;
        REQUIRE_EQ(driver_construct_add(&call_driver), ERROR_NONE);
        REQUIRE_EQ(device_construct_add(&device, "device_call_test"), ERROR_NONE);
    }

    ~Fixture() {
        CHECK_EQ(device_stop(&device), ERROR_NONE);
        CHECK_EQ(device_remove(&device), ERROR_NONE);
        CHECK_EQ(device_destruct(&device), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&call_driver), ERROR_NONE);
    }

    void start_reader() {
        reader = thread_alloc_full("reader", 4096, [](void* context) -> int32_t {
            auto* fixture = static_cast<Fixture*>(context);
            int32_t dy;
            return mouse_read_delta(&fixture->device, &fixture->dx, &dy);
        }, this, tskNO_AFFINITY);
        REQUIRE_EQ(thread_start(reader), ERROR_NONE);
        while (!in_call) {
            delay_millis(1);
        }
    }

    int32_t join_reader() {
        CHECK_EQ(thread_join(reader, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
        const int32_t result = thread_get_return_code(reader);
        thread_free(reader);
        return result;
    }
};

} // namespace

TEST_CASE("calls into a driver should fail unless the device is started") {
    Fixture fixture;
    int32_t dx, dy;
    release_call = true;
    CHECK_EQ(mouse_read_delta(&fixture.device, &dx, &dy), ERROR_INVALID_STATE);
    CHECK_EQ(device_start(&fixture.device), ERROR_NONE);
    CHECK_EQ(mouse_read_delta(&fixture.device, &dx, &dy), ERROR_NONE);
    CHECK_EQ(device_stop(&fixture.device), ERROR_NONE);
    CHECK_EQ(mouse_read_delta(&fixture.device, &dx, &dy), ERROR_INVALID_STATE);
}

TEST_CASE("device_stop should wait for a call into the driver and refuse new ones") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.device), ERROR_NONE);
    fixture.start_reader();

    Thread* stopper = thread_alloc_full("stopper", 4096, [](void* context) -> int32_t {
        return device_stop(static_cast<Device*>(context));
    }, &fixture.device, tskNO_AFFINITY);
    REQUIRE_EQ(thread_start(stopper), ERROR_NONE);
    delay_millis(50);
    CHECK(driver_running.load());
    CHECK_EQ(device_call_begin(&fixture.device), ERROR_INVALID_STATE);

    release_call = true;
    CHECK_EQ(fixture.join_reader(), ERROR_NONE);
    CHECK_EQ(fixture.dx, 1);
    CHECK_EQ(thread_join(stopper, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
    CHECK_EQ(thread_get_return_code(stopper), ERROR_NONE);
    thread_free(stopper);
    CHECK_FALSE(stopped_during_call.load());
    CHECK_FALSE(driver_running.load());
}

TEST_CASE("device_stop should fail when a call into the driver doesn't return, and the device should keep working") {
    Fixture fixture;
    REQUIRE_EQ(device_start(&fixture.device), ERROR_NONE);
    fixture.start_reader();

    CHECK_EQ(device_stop(&fixture.device), ERROR_RESOURCE_BUSY);
    CHECK(device_is_ready(&fixture.device));
    CHECK(driver_running.load());
    CHECK_EQ(device_call_begin(&fixture.device), ERROR_NONE);
    device_call_end(&fixture.device);

    release_call = true;
    CHECK_EQ(fixture.join_reader(), ERROR_NONE);
}

TEST_CASE("device_call_begin_wait should wait until the device stopped") {
    Fixture fixture;
    CHECK_EQ(device_call_begin_wait(&fixture.device), ERROR_INVALID_STATE);
    REQUIRE_EQ(device_start(&fixture.device), ERROR_NONE);
    CHECK_EQ(device_call_begin_wait(&fixture.device), ERROR_NONE);
    device_call_end(&fixture.device);
    fixture.start_reader();

    Thread* stopper = thread_alloc_full("stopper", 4096, [](void* context) -> int32_t {
        return device_stop(static_cast<Device*>(context));
    }, &fixture.device, tskNO_AFFINITY);
    REQUIRE_EQ(thread_start(stopper), ERROR_NONE);
    delay_millis(50);

    Thread* waiter = thread_alloc_full("waiter", 4096, [](void* context) -> int32_t {
        const error_t error = device_call_begin_wait(static_cast<Device*>(context));
        // The driver must have stopped by now
        return driver_running ? ERROR_UNDEFINED : error;
    }, &fixture.device, tskNO_AFFINITY);
    REQUIRE_EQ(thread_start(waiter), ERROR_NONE);
    delay_millis(50);
    CHECK_NE(thread_get_state(waiter), THREAD_STATE_STOPPED);

    release_call = true;
    CHECK_EQ(fixture.join_reader(), ERROR_NONE);
    for (Thread* thread : { stopper, waiter }) {
        CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
    }
    CHECK_EQ(thread_get_return_code(stopper), ERROR_NONE);
    CHECK_EQ(thread_get_return_code(waiter), ERROR_INVALID_STATE);
    thread_free(stopper);
    thread_free(waiter);
}
