#include "doctest.h"
#include <tactility/concurrent/thread.h>
#include <tactility/concurrent/timer.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/freertos/task.h>

#include <atomic>
#include <initializer_list>

/**
 * Keeps the polls of kernel_init() from running, for tests that count polls.
 * The test must not block while this exists.
 */
class NoTimerPolls {
    const UBaseType_t priority = uxTaskPriorityGet(nullptr);

public:
    NoTimerPolls() {
        static_assert(configTIMER_TASK_PRIORITY < configMAX_PRIORITIES - 1);
        vTaskPrioritySet(nullptr, configMAX_PRIORITIES - 1);
    }
    ~NoTimerPolls() { vTaskPrioritySet(nullptr, priority); }
};

static bool probe_present = false;
static int probe_driver_start_called = 0;
static int probe_driver_stop_called = 0;

static error_t probe_driver_probe(Device*) { return probe_present ? ERROR_NONE : ERROR_NOT_FOUND; }
static error_t probe_driver_start(Device*) { probe_driver_start_called++; return ERROR_NONE; }
static error_t probe_driver_stop(Device*) { probe_driver_stop_called++; return ERROR_NONE; }

static Driver probe_driver = {
    .name = "hotplug_test_probe_driver",
    .compatible = (const char*[]) { "hotplug_test,probe", nullptr },
    .start_device = probe_driver_start,
    .stop_device = probe_driver_stop,
    .probe = probe_driver_probe,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("device_hotplug_poll_once starts/stops a probe-capable device after debounce") {
    const NoTimerPolls no_timer_polls;
    probe_present = false;
    probe_driver_start_called = 0;
    probe_driver_stop_called = 0;

    static Device device {
        .name = "hotplug_probe_device",
        .config = nullptr,
        .parent = nullptr,
    };

    CHECK_EQ(driver_construct_add(&probe_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&device, "hotplug_test,probe"), ERROR_NONE);
    device_hotplug_register(&device);

    // Not present: repeated polling never starts it.
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_EQ(probe_driver_start_called, 0);
    CHECK_FALSE(device_is_ready(&device));

    // Present: needs DEVICE_HOTPLUG_DEBOUNCE_COUNT consecutive polls before it actually starts.
    probe_present = true;
    for (int i = 0; i < DEVICE_HOTPLUG_DEBOUNCE_COUNT - 1; i++) {
        CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        CHECK_FALSE(device_is_ready(&device));
    }
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK(device_is_ready(&device));
    CHECK_EQ(probe_driver_start_called, 1);

    // Already started: further polls while still present don't restart it.
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_EQ(probe_driver_start_called, 1);

    // Absent again: needs the same debounce before it stops.
    probe_present = false;
    for (int i = 0; i < DEVICE_HOTPLUG_DEBOUNCE_COUNT - 1; i++) {
        CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        CHECK(device_is_ready(&device));
    }
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_FALSE(device_is_ready(&device));
    CHECK_EQ(probe_driver_stop_called, 1);

    // Only started/stopped, never removed/destructed.
    CHECK(device_is_added(&device));

    device_hotplug_unregister(&device);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&probe_driver), ERROR_NONE);
}

TEST_CASE("device_start skips probe() for a device that isn't registered with the hotplug poller") {
    probe_present = false;
    probe_driver_start_called = 0;

    static Device device {
        .name = "hotplug_unregistered_device",
        .config = nullptr,
        .parent = nullptr,
    };

    CHECK_EQ(driver_construct_add(&probe_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&device, "hotplug_test,probe"), ERROR_NONE);

    // Like a devicetree node with status "disabled" that is started explicitly
    CHECK_EQ(device_start(&device), ERROR_NONE);
    CHECK(device_is_ready(&device));
    CHECK_EQ(probe_driver_start_called, 1);

    // Registered devices are probed: an absent one doesn't start
    CHECK_EQ(device_stop(&device), ERROR_NONE);
    device_hotplug_register(&device);
    CHECK_NE(device_start(&device), ERROR_NONE);
    CHECK_FALSE(device_is_ready(&device));

    device_hotplug_unregister(&device);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&probe_driver), ERROR_NONE);
}

static int mandatory_driver_start_called = 0;

static error_t mandatory_driver_start(Device*) { mandatory_driver_start_called++; return ERROR_NONE; }
static error_t mandatory_driver_stop(Device*) { return ERROR_NONE; }

static Driver mandatory_driver = {
    .name = "hotplug_test_mandatory_driver",
    .compatible = (const char*[]) { "hotplug_test,mandatory", nullptr },
    .start_device = mandatory_driver_start,
    .stop_device = mandatory_driver_stop,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("device_hotplug_poll_once starts a mandatory (probe == NULL) device unconditionally on the first call") {
    const NoTimerPolls no_timer_polls;
    mandatory_driver_start_called = 0;

    static Device device {
        .name = "hotplug_mandatory_device",
        .config = nullptr,
        .parent = nullptr,
    };

    CHECK_EQ(driver_construct_add(&mandatory_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&device, "hotplug_test,mandatory"), ERROR_NONE);
    device_hotplug_register(&device);

    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK(device_is_ready(&device));
    CHECK_EQ(mandatory_driver_start_called, 1);

    // Already started: further polls don't restart it.
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_EQ(mandatory_driver_start_called, 1);

    device_hotplug_unregister(&device);
    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&mandatory_driver), ERROR_NONE);
}

static std::atomic<bool> blocking_probe_block { false };
static std::atomic<bool> blocking_probe_entered { false };
static std::atomic<bool> blocking_probe_release { false };
static std::atomic<int> blocking_driver_stop_called { 0 };
static std::atomic<bool> blocking_probe_saw_stop { false };

static error_t blocking_driver_probe(Device*) {
    // Only the first probe() blocks: the hotplug timer can probe the device too
    if (blocking_probe_block.exchange(false)) {
        blocking_probe_entered = true;
        while (!blocking_probe_release) {
            delay_millis(1);
        }
        blocking_probe_saw_stop = blocking_driver_stop_called > 0;
    }
    return ERROR_NONE;
}
static error_t blocking_driver_start(Device*) { return ERROR_NONE; }
static error_t blocking_driver_stop(Device*) { blocking_driver_stop_called++; return ERROR_NONE; }

static Driver blocking_probe_driver = {
    .name = "hotplug_test_blocking_probe_driver",
    .compatible = (const char*[]) { "hotplug_test,blocking_probe", nullptr },
    .start_device = blocking_driver_start,
    .stop_device = blocking_driver_stop,
    .probe = blocking_driver_probe,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("device_stop waits for a probe() that is in progress") {
    static Device device {
        .name = "hotplug_blocking_probe_device",
        .config = nullptr,
        .parent = nullptr,
    };
    blocking_probe_block = false;
    blocking_probe_entered = false;
    blocking_probe_release = false;
    blocking_driver_stop_called = 0;
    blocking_probe_saw_stop = false;

    CHECK_EQ(driver_construct_add(&blocking_probe_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&device, "hotplug_test,blocking_probe"), ERROR_NONE);
    {
        const NoTimerPolls no_timer_polls;
        device_hotplug_register(&device);
        CHECK_EQ(device_start(&device), ERROR_NONE);
        // The poller knows that the device is present, so it doesn't start it again after device_stop()
        for (int i = 0; i < DEVICE_HOTPLUG_DEBOUNCE_COUNT; i++) {
            CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        }
    }

    blocking_probe_block = true;
    auto* poller = thread_alloc_full("hotplug_poller", 4096, [](void*) -> int32_t {
        device_hotplug_poll_once();
        return 0;
    }, nullptr, -1);
    CHECK_EQ(thread_start(poller), ERROR_NONE);
    while (!blocking_probe_entered) {
        delay_millis(1);
    }

    // Another poll doesn't probe the device at the same time, which would end the wait of device_stop() too early
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);

    auto* stopper = thread_alloc_full("hotplug_stopper", 4096, [](void*) -> int32_t {
        return device_stop(&device);
    }, nullptr, -1);
    CHECK_EQ(thread_start(stopper), ERROR_NONE);
    delay_millis(20);
    CHECK_EQ(blocking_driver_stop_called.load(), 0);

    blocking_probe_release = true;
    CHECK_EQ(thread_join(poller, 1000, 1), ERROR_NONE);
    CHECK_EQ(thread_join(stopper, 1000, 1), ERROR_NONE);
    CHECK_EQ(thread_get_return_code(stopper), ERROR_NONE);
    thread_free(poller);
    thread_free(stopper);
    CHECK_FALSE(blocking_probe_saw_stop.load());
    CHECK_EQ(blocking_driver_stop_called.load(), 1);

    device_hotplug_unregister(&device);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&blocking_probe_driver), ERROR_NONE);
}

static int counting_probe_calls = 0;

static error_t counting_driver_probe(Device*) {
    counting_probe_calls++;
    return ERROR_NOT_FOUND;
}

static Driver counting_driver = {
    .name = "hotplug_test_counting_driver",
    .compatible = (const char*[]) { "hotplug_test,counting", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = counting_driver_probe,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("device_hotplug_poll_once probes every registered device once per poll, also after its round counter wraps") {
    const NoTimerPolls no_timer_polls;
    static Device first {
        .name = "hotplug_counting_first",
        .config = nullptr,
        .parent = nullptr,
    };
    static Device second {
        .name = "hotplug_counting_second",
        .config = nullptr,
        .parent = nullptr,
    };

    CHECK_EQ(driver_construct_add(&counting_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&first, "hotplug_test,counting"), ERROR_NONE);
    device_hotplug_register(&first);

    // More polls than the round counter has values
    for (int i = 0; i < 300; i++) {
        counting_probe_calls = 0;
        CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        CHECK_EQ(counting_probe_calls, 1);
    }

    // A new device is probed in the next poll, whatever the value of the round counter is
    for (int i = 0; i < 256; i++) {
        CHECK_EQ(device_construct_add(&second, "hotplug_test,counting"), ERROR_NONE);
        device_hotplug_register(&second);
        counting_probe_calls = 0;
        CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        CHECK_EQ(counting_probe_calls, 2);
        device_hotplug_unregister(&second);
        CHECK_EQ(device_remove(&second), ERROR_NONE);
        CHECK_EQ(device_destruct(&second), ERROR_NONE);
    }
    CHECK_EQ(device_construct_add(&second, "hotplug_test,counting"), ERROR_NONE);
    device_hotplug_register(&second);

    // Registering twice doesn't probe twice
    device_hotplug_register(&second);
    counting_probe_calls = 0;
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_EQ(counting_probe_calls, 2);

    // An unregistered device isn't probed
    device_hotplug_unregister(&first);
    counting_probe_calls = 0;
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_EQ(counting_probe_calls, 1);

    device_hotplug_unregister(&second);
    CHECK_EQ(device_remove(&second), ERROR_NONE);
    CHECK_EQ(device_destruct(&second), ERROR_NONE);
    CHECK_EQ(device_remove(&first), ERROR_NONE);
    CHECK_EQ(device_destruct(&first), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&counting_driver), ERROR_NONE);
}

static std::atomic<bool> slow_probe_block { false };
static std::atomic<bool> slow_probe_entered { false };
static std::atomic<bool> slow_probe_done { false };

static error_t slow_driver_probe(Device*) {
    if (slow_probe_block.exchange(false)) {
        slow_probe_entered = true;
        delay_millis(1500);
        slow_probe_done = true;
    }
    return ERROR_NOT_FOUND;
}

static Driver slow_driver = {
    .name = "hotplug_test_slow_driver",
    .compatible = (const char*[]) { "hotplug_test,slow", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = slow_driver_probe,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("a slow probe() of the hotplug poller doesn't delay software timers") {
    static Device device {
        .name = "hotplug_slow_probe_device",
        .config = nullptr,
        .parent = nullptr,
    };
    CHECK_EQ(driver_construct_add(&slow_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&device, "hotplug_test,slow"), ERROR_NONE);
    slow_probe_entered = false;
    slow_probe_done = false;
    slow_probe_block = true;
    device_hotplug_register(&device);

    // The polls of kernel_init() run at least every second
    for (int waited = 0; !slow_probe_entered && waited < 3000; waited++) {
        delay_millis(1);
    }
    REQUIRE(slow_probe_entered);

    static std::atomic<int> ticks { 0 };
    ticks = 0;
    Timer* timer = timer_alloc(TIMER_TYPE_PERIODIC, pdMS_TO_TICKS(10), [](void*) { ticks++; }, nullptr);
    REQUIRE(timer != nullptr);
    CHECK_EQ(timer_start(timer), ERROR_NONE);
    delay_millis(500);
    CHECK_EQ(timer_stop(timer), ERROR_NONE);
    timer_free(timer);
    // About 50 while probe() still blocks
    CHECK_GE(ticks.load(), 40);

    device_hotplug_unregister(&device);
    while (!slow_probe_done) {
        delay_millis(1);
    }
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    // The poll releases its reference after probe() returned
    error_t error;
    for (int tries = 0; (error = device_destruct(&device)) == ERROR_RESOURCE_BUSY && tries < 1000; tries++) {
        delay_millis(1);
    }
    CHECK_EQ(error, ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&slow_driver), ERROR_NONE);
}

static std::atomic<bool> watch_present { false };
static std::atomic<int> watch_probe_calls { 0 };
static std::atomic<int> watch_calls { 0 };
static std::atomic<int> unwatch_calls { 0 };
static std::atomic<error_t> watch_result { ERROR_NONE };
static std::atomic<bool> watch_start_block { false };
static std::atomic<bool> watch_start_entered { false };

static error_t watch_driver_probe(Device*) {
    watch_probe_calls++;
    return watch_present ? ERROR_NONE : ERROR_NOT_FOUND;
}

static error_t watch_driver_start(Device*) {
    watch_start_entered = true;
    while (watch_start_block) {
        delay_millis(1);
    }
    return ERROR_NONE;
}

static error_t watch_driver_stop(Device*) { return ERROR_NONE; }

static error_t watch_driver_watch(Device*, bool watch) {
    if (!watch) {
        unwatch_calls++;
        return ERROR_NONE;
    }
    watch_calls++;
    return watch_result;
}

static Driver watch_driver = {
    .name = "hotplug_test_watch_driver",
    .compatible = (const char*[]) { "hotplug_test,watch", nullptr },
    .start_device = watch_driver_start,
    .stop_device = watch_driver_stop,
    .probe = watch_driver_probe,
    .api = nullptr,
    .device_type = nullptr,
    .watch = watch_driver_watch,
    .internal = nullptr,
};

static bool wait_for_started(Device* device, bool started, int timeout_ms) {
    for (int waited = 0; device_is_ready(device) != started && waited < timeout_ms; waited++) {
        delay_millis(1);
    }
    return device_is_ready(device) == started;
}

struct WatchedDevice {
    Device device {
        .name = "hotplug_watched_device",
        .config = nullptr,
        .parent = nullptr,
    };

    explicit WatchedDevice(error_t watch_error) {
        watch_present = false;
        watch_probe_calls = 0;
        watch_calls = 0;
        unwatch_calls = 0;
        watch_result = watch_error;
        watch_start_block = false;
        watch_start_entered = false;
        check(driver_construct_add(&watch_driver) == ERROR_NONE);
        check(device_construct_add(&device, "hotplug_test,watch") == ERROR_NONE);
        device_hotplug_register(&device);
    }

    ~WatchedDevice() {
        device_hotplug_unregister(&device);
        CHECK_EQ(device_stop(&device), ERROR_NONE);
        CHECK_EQ(device_remove(&device), ERROR_NONE);
        // A notification that is queued holds a reference
        error_t error;
        for (int tries = 0; (error = device_destruct(&device)) == ERROR_RESOURCE_BUSY && tries < 1000; tries++) {
            delay_millis(1);
        }
        CHECK_EQ(error, ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&watch_driver), ERROR_NONE);
    }
};

TEST_CASE("a watched device isn't polled, and starts and stops on device_hotplug_notify") {
    WatchedDevice watched(ERROR_NONE);
    CHECK_EQ(watch_calls.load(), 1);

    watch_present = true;
    delay_millis(1500);
    CHECK_EQ(watch_probe_calls.load(), 0);
    CHECK_FALSE(device_is_ready(&watched.device));

    device_hotplug_notify(&watched.device);
    CHECK(wait_for_started(&watched.device, true, 500));

    watch_present = false;
    device_hotplug_notify(&watched.device);
    CHECK(wait_for_started(&watched.device, false, 500));

    device_hotplug_unregister(&watched.device);
    CHECK_EQ(unwatch_calls.load(), 1);
}

TEST_CASE("device_hotplug_poll_once probes a watched device") {
    WatchedDevice watched(ERROR_NONE);
    watch_present = true;
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK(device_is_ready(&watched.device));
}

TEST_CASE("a device whose watch fails is polled") {
    WatchedDevice watched(ERROR_NOT_SUPPORTED);
    watch_present = true;
    CHECK(wait_for_started(&watched.device, true, 3000));
    device_hotplug_unregister(&watched.device);
    CHECK_EQ(unwatch_calls.load(), 0);
}

TEST_CASE("a notification for a device that is starting is handled by a later poll") {
    WatchedDevice watched(ERROR_NONE);
    watch_present = true;
    watch_start_block = true;
    // The poll at boot starts the device
    auto* starter = thread_alloc_full("hotplug_starter", 4096, [](void*) -> int32_t {
        return device_hotplug_poll_once();
    }, nullptr, -1);
    REQUIRE(starter != nullptr);
    CHECK_EQ(thread_start(starter), ERROR_NONE);
    while (!watch_start_entered) {
        delay_millis(1);
    }

    // The hardware is gone while the device starts
    watch_present = false;
    const int probe_calls = watch_probe_calls;
    device_hotplug_notify(&watched.device);
    delay_millis(50);
    CHECK_EQ(watch_probe_calls.load(), probe_calls);
    watch_start_block = false;
    CHECK_EQ(thread_join(starter, 1000, 1), ERROR_NONE);
    thread_free(starter);
    CHECK(device_is_ready(&watched.device));

    CHECK(wait_for_started(&watched.device, false, 3000));
}

static std::atomic<int> failing_driver_start_called { 0 };
static std::atomic<error_t> failing_driver_error { ERROR_IO };

static error_t failing_driver_start(Device*) {
    failing_driver_start_called++;
    return failing_driver_error;
}

static Driver failing_driver = {
    .name = "hotplug_test_failing_driver",
    .compatible = (const char*[]) { "hotplug_test,failing", nullptr },
    .start_device = failing_driver_start,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("a device without probe() that fails to start isn't ready and is only tried again after it is registered again") {
    static Device device {
        .name = "hotplug_failing_device",
        .config = nullptr,
        .parent = nullptr,
    };
    // The kernel returns some of these itself when another task starts the device
    for (const error_t driver_error : { ERROR_IO, ERROR_INVALID_STATE, ERROR_RESOURCE_BUSY }) {
        CAPTURE(driver_error);
        failing_driver_error = driver_error;
        failing_driver_start_called = 0;
        CHECK_EQ(driver_construct_add(&failing_driver), ERROR_NONE);
        CHECK_EQ(device_construct_add(&device, "hotplug_test,failing"), ERROR_NONE);
        int calls;
        {
            const NoTimerPolls no_timer_polls;
            device_hotplug_register(&device);
            CHECK_EQ(device_hotplug_poll_once(), driver_error);
            CHECK_FALSE(device_is_ready(&device));
            CHECK_EQ(device_get_start_error(&device), driver_error);
            calls = failing_driver_start_called;
            CHECK_EQ(calls, 1);
            CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        }
        // Covers the polls of the timer too
        delay_millis(1100);
        CHECK_EQ(failing_driver_start_called.load(), calls);

        {
            const NoTimerPolls no_timer_polls;
            device_hotplug_unregister(&device);
            device_hotplug_register(&device);
            CHECK_EQ(device_hotplug_poll_once(), driver_error);
            CHECK_EQ(failing_driver_start_called.load(), calls + 1);
        }

        device_hotplug_unregister(&device);
        CHECK_EQ(device_remove(&device), ERROR_NONE);
        CHECK_EQ(device_destruct(&device), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&failing_driver), ERROR_NONE);
    }
    failing_driver_error = ERROR_IO;
}

/** Starts when the device named by its config is ready, or right away without a config */
static error_t dependent_driver_start(Device* device) {
    if (device->config == nullptr) {
        return ERROR_NONE;
    }
    Device* dependency = nullptr;
    if (device_get_by_name(static_cast<const char*>(device->config), &dependency) != ERROR_NONE) {
        return ERROR_PROBE_DEFER;
    }
    const bool ready = device_is_ready(dependency);
    device_put(dependency);
    return ready ? ERROR_NONE : ERROR_PROBE_DEFER;
}

static Driver dependent_driver = {
    .name = "hotplug_test_dependent_driver",
    .compatible = (const char*[]) { "hotplug_test,dependent", nullptr },
    .start_device = dependent_driver_start,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

/** Two devices of the dependent driver, a and b, with the name of the device that each needs (or nullptr) */
struct DependentDevices {
    Device a;
    Device b;

    DependentDevices(const char* a_needs, const char* b_needs) :
        a { .name = "hotplug_dependent_a", .config = a_needs, .parent = nullptr },
        b { .name = "hotplug_dependent_b", .config = b_needs, .parent = nullptr } {
        check(driver_construct_add(&dependent_driver) == ERROR_NONE);
        check(device_construct_add(&a, "hotplug_test,dependent") == ERROR_NONE);
        check(device_construct_add(&b, "hotplug_test,dependent") == ERROR_NONE);
    }

    ~DependentDevices() {
        for (auto* device : { &b, &a }) {
            device_hotplug_unregister(device);
            CHECK_EQ(device_stop(device), ERROR_NONE);
            CHECK_EQ(device_remove(device), ERROR_NONE);
            CHECK_EQ(device_destruct(device), ERROR_NONE);
        }
        CHECK_EQ(driver_remove_destruct(&dependent_driver), ERROR_NONE);
    }
};

TEST_CASE("a device that is registered before the device it needs starts in the same poll") {
    const NoTimerPolls no_timer_polls;
    DependentDevices devices("hotplug_dependent_b", nullptr);
    device_hotplug_register(&devices.a);
    device_hotplug_register(&devices.b);

    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK(device_is_ready(&devices.a));
    CHECK(device_is_ready(&devices.b));
    CHECK_EQ(device_get_start_error(&devices.a), ERROR_NONE);
}

TEST_CASE("a device whose dependency is missing waits, and doesn't stop the poll") {
    const NoTimerPolls no_timer_polls;
    DependentDevices devices("hotplug_missing_device", nullptr);
    device_hotplug_register(&devices.a);
    device_hotplug_register(&devices.b);

    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_FALSE(device_is_ready(&devices.a));
    CHECK_EQ(device_get_start_error(&devices.a), ERROR_PROBE_DEFER);
    CHECK(device_is_ready(&devices.b));
}

TEST_CASE("devices that need each other wait, and the poll ends") {
    const NoTimerPolls no_timer_polls;
    DependentDevices devices("hotplug_dependent_b", "hotplug_dependent_a");
    device_hotplug_register(&devices.a);
    device_hotplug_register(&devices.b);

    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_FALSE(device_is_ready(&devices.a));
    CHECK_FALSE(device_is_ready(&devices.b));
    CHECK_EQ(device_get_start_error(&devices.a), ERROR_PROBE_DEFER);
    CHECK_EQ(device_get_start_error(&devices.b), ERROR_PROBE_DEFER);
}

TEST_CASE("a waiting device starts after the device it needs was started by others") {
    DependentDevices devices("hotplug_dependent_b", nullptr);
    {
        const NoTimerPolls no_timer_polls;
        device_hotplug_register(&devices.a);
        CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
        CHECK_FALSE(device_is_ready(&devices.a));
    }

    // b isn't registered with the poller
    CHECK_EQ(device_start(&devices.b), ERROR_NONE);
    for (int waited = 0; !device_is_ready(&devices.a) && waited < 3000; waited++) {
        delay_millis(1);
    }
    CHECK(device_is_ready(&devices.a));
}

TEST_CASE("device_hotplug_poll_once returns the error of a failed start when another device waits") {
    const NoTimerPolls no_timer_polls;
    static Device failing {
        .name = "hotplug_failing_with_waiting",
        .config = nullptr,
        .parent = nullptr,
    };
    CHECK_EQ(driver_construct_add(&failing_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&failing, "hotplug_test,failing"), ERROR_NONE);
    {
        DependentDevices devices("hotplug_dependent_b", nullptr);
        device_hotplug_register(&failing);
        device_hotplug_register(&devices.a);
        device_hotplug_register(&devices.b);
        CHECK_EQ(device_hotplug_poll_once(), ERROR_IO);
        CHECK(device_is_ready(&devices.a));
    }
    {
        DependentDevices devices("hotplug_missing_device", nullptr);
        // Tried again after it is registered again
        device_hotplug_unregister(&failing);
        device_hotplug_register(&failing);
        device_hotplug_register(&devices.a);
        CHECK_EQ(device_hotplug_poll_once(), ERROR_IO);
        CHECK_EQ(device_get_start_error(&devices.a), ERROR_PROBE_DEFER);
    }
    device_hotplug_unregister(&failing);
    CHECK_EQ(device_remove(&failing), ERROR_NONE);
    CHECK_EQ(device_destruct(&failing), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&failing_driver), ERROR_NONE);
}

static bool failing_probe_present = false;

static Driver failing_probe_driver = {
    .name = "hotplug_test_failing_probe_driver",
    .compatible = (const char*[]) { "hotplug_test,failing_probe", nullptr },
    .start_device = failing_driver_start,
    .stop_device = nullptr,
    .probe = [](Device*) -> error_t { return failing_probe_present ? ERROR_NONE : ERROR_NOT_FOUND; },
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

TEST_CASE("the start error of a device tells that its hardware disappeared") {
    const NoTimerPolls no_timer_polls;
    static Device device {
        .name = "hotplug_failing_probe_device",
        .config = nullptr,
        .parent = nullptr,
    };
    failing_probe_present = true;
    CHECK_EQ(driver_construct_add(&failing_probe_driver), ERROR_NONE);
    CHECK_EQ(device_construct_add(&device, "hotplug_test,failing_probe"), ERROR_NONE);
    device_hotplug_register(&device);
    for (int i = 0; i < DEVICE_HOTPLUG_DEBOUNCE_COUNT; i++) {
        device_hotplug_poll_once();
    }
    CHECK_EQ(device_get_start_error(&device), ERROR_IO);

    failing_probe_present = false;
    device_hotplug_poll_once();
    CHECK_EQ(device_get_start_error(&device), ERROR_NOT_FOUND);

    device_hotplug_unregister(&device);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&failing_probe_driver), ERROR_NONE);
}
