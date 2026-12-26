#include "doctest.h"

#include <service/manager.h>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

// Defined in service_instance.cpp. Internal-only, exposed here to test try_get/put gating.
extern "C" void service_instance_set_state(ServiceInstance* instance, ServiceState state);

static int create_called = 0;
static int destroy_called = 0;
static int on_start_called = 0;
static int on_stop_called = 0;
static error_t on_start_result = ERROR_NONE;
static const ServiceManifest* last_create_manifest = nullptr;
static const ServiceManifest* last_destroy_manifest = nullptr;

static void* test_create_service(const ServiceManifest* manifest) {
    create_called++;
    last_create_manifest = manifest;
    return nullptr;
}

static void test_destroy_service(const ServiceManifest* manifest, void*) {
    destroy_called++;
    last_destroy_manifest = manifest;
}

static error_t test_on_start(ServiceInstance*, void*) {
    on_start_called++;
    return on_start_result;
}

static void test_on_stop(ServiceInstance*, void*) {
    on_stop_called++;
}

static void reset_counters() {
    create_called = 0;
    destroy_called = 0;
    on_start_called = 0;
    on_stop_called = 0;
    on_start_result = ERROR_NONE;
    last_create_manifest = nullptr;
    last_destroy_manifest = nullptr;
}

TEST_CASE("ServiceInstance construction and destruction") {
    reset_counters();

    static const ServiceManifest manifest = {
        .id = "instance-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service,
        .on_start = test_on_start,
        .on_stop = test_on_stop
    };

    ServiceInstance instance = { .manifest = nullptr, .data = nullptr, .internal = nullptr };

    CHECK_EQ(service_instance_construct(&instance, &manifest), ERROR_NONE);
    CHECK_NE(instance.internal, nullptr);
    CHECK_EQ(instance.manifest, &manifest);
    CHECK_EQ(create_called, 1);
    CHECK_EQ(last_create_manifest, &manifest);
    CHECK_EQ(service_instance_get_state(&instance), SERVICE_STATE_STOPPED);

    CHECK_EQ(service_instance_destruct(&instance), ERROR_NONE);
    CHECK_EQ(instance.internal, nullptr);
    CHECK_EQ(destroy_called, 1);
    CHECK_EQ(last_destroy_manifest, &manifest);
}

TEST_CASE("service_manager_add rejects duplicate ids") {
    reset_counters();

    static const ServiceManifest manifest = {
        .id = "duplicate-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service
    };

    CHECK_EQ(service_manager_add(&manifest, false), ERROR_NONE);
    CHECK_EQ(service_manager_add(&manifest, false), ERROR_INVALID_ARGUMENT);

    CHECK_EQ(service_manager_remove("duplicate-test"), ERROR_NONE);
}

TEST_CASE("service_registration start/stop lifecycle") {
    reset_counters();

    static const ServiceManifest manifest = {
        .id = "lifecycle-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service,
        .on_start = test_on_start,
        .on_stop = test_on_stop
    };

    CHECK_EQ(service_manager_add(&manifest, false), ERROR_NONE);
    CHECK_EQ(service_manager_get_state("lifecycle-test"), SERVICE_STATE_STOPPED);

    CHECK_EQ(service_manager_start("lifecycle-test"), ERROR_NONE);
    CHECK_EQ(on_start_called, 1);
    CHECK_EQ(service_manager_get_state("lifecycle-test"), SERVICE_STATE_STARTED);
    CHECK_NE(service_manager_find_instance("lifecycle-test"), nullptr);

    // Starting again while already started should fail
    CHECK_EQ(service_manager_start("lifecycle-test"), ERROR_INVALID_STATE);

    // Removing while running should fail
    CHECK_EQ(service_manager_remove("lifecycle-test"), ERROR_INVALID_STATE);

    CHECK_EQ(service_manager_stop("lifecycle-test"), ERROR_NONE);
    CHECK_EQ(on_stop_called, 1);
    CHECK_EQ(service_manager_get_state("lifecycle-test"), SERVICE_STATE_STOPPED);
    CHECK_EQ(service_manager_find_instance("lifecycle-test"), nullptr);

    // Stopping again while already stopped should fail
    CHECK_EQ(service_manager_stop("lifecycle-test"), ERROR_NOT_FOUND);

    CHECK_EQ(service_manager_remove("lifecycle-test"), ERROR_NONE);
}

TEST_CASE("service_manager_add with auto_start") {
    reset_counters();

    static const ServiceManifest manifest = {
        .id = "auto-start-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service,
        .on_start = test_on_start,
        .on_stop = test_on_stop
    };

    CHECK_EQ(service_manager_add(&manifest, true), ERROR_NONE);
    CHECK_EQ(on_start_called, 1);
    CHECK_EQ(service_manager_get_state("auto-start-test"), SERVICE_STATE_STARTED);

    CHECK_EQ(service_manager_stop("auto-start-test"), ERROR_NONE);
    CHECK_EQ(service_manager_remove("auto-start-test"), ERROR_NONE);
}

TEST_CASE("service_manager_start failure leaves service stopped") {
    reset_counters();
    on_start_result = ERROR_RESOURCE;

    static const ServiceManifest manifest = {
        .id = "failing-start-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service,
        .on_start = test_on_start,
        .on_stop = test_on_stop
    };

    CHECK_EQ(service_manager_add(&manifest, false), ERROR_NONE);
    CHECK_EQ(service_manager_start("failing-start-test"), ERROR_RESOURCE);
    CHECK_EQ(service_manager_get_state("failing-start-test"), SERVICE_STATE_STOPPED);
    CHECK_EQ(service_manager_find_instance("failing-start-test"), nullptr);

    CHECK_EQ(service_manager_remove("failing-start-test"), ERROR_NONE);
}

TEST_CASE("service_registration lookup functions with unknown id") {
    CHECK_EQ(service_manager_get_state("unknown-service-id"), SERVICE_STATE_STOPPED);
    CHECK_EQ(service_manager_find_manifest("unknown-service-id"), nullptr);
    CHECK_EQ(service_manager_find_instance("unknown-service-id"), nullptr);
    CHECK_EQ(service_manager_start("unknown-service-id"), ERROR_NOT_FOUND);
    CHECK_EQ(service_manager_stop("unknown-service-id"), ERROR_NOT_FOUND);
    CHECK_EQ(service_manager_remove("unknown-service-id"), ERROR_NOT_FOUND);
}

// Runs a function on another task. The service manager can only be used by tasks of FreeRTOS, not by std::thread.
class TestThread {
    std::function<void()> function;
    Thread* thread;

public:
    explicit TestThread(std::function<void()> function) : function(std::move(function)) {
        thread = thread_alloc_full("service_test", 8192, [](void* context) -> int32_t {
            static_cast<TestThread*>(context)->function();
            return 0;
        }, this, tskNO_AFFINITY);
        REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    }

    TestThread(const TestThread&) = delete;

    ~TestThread() { join(); }

    void join() {
        if (thread != nullptr) {
            thread_join(thread, portMAX_DELAY, 1);
            thread_free(thread);
            thread = nullptr;
        }
    }
};

// Blocks one callback of a service until the test releases it
struct Gate {
    std::atomic<bool> entered = false;
    std::atomic<bool> released = false;

    void pass() {
        entered = true;
        while (!released) {
            delay_millis(1);
        }
    }

    bool awaitEntered() const {
        for (int i = 0; i < 2000 && !entered; i++) {
            delay_millis(1);
        }
        return entered;
    }
};

TEST_CASE("A service can't be stopped, started or removed while it starts") {
    static Gate gate;
    static std::atomic<int> stops = 0;
    static const ServiceManifest manifest = {
        .id = "slow-start-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service,
        .on_start = [](ServiceInstance*, void*) { gate.pass(); return ERROR_NONE; },
        .on_stop = [](ServiceInstance*, void*) { stops++; }
    };
    REQUIRE_EQ(service_manager_add(&manifest, false), ERROR_NONE);

    error_t start_result = ERROR_UNDEFINED;
    TestThread starter([&start_result] { start_result = service_manager_start(manifest.id); });
    CHECK(gate.awaitEntered());
    CHECK_EQ(service_manager_get_state(manifest.id), SERVICE_STATE_STARTING);
    CHECK_NE(service_manager_find_instance(manifest.id), nullptr);
    CHECK_EQ(service_manager_stop(manifest.id), ERROR_INVALID_STATE);
    CHECK_EQ(service_manager_start(manifest.id), ERROR_INVALID_STATE);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_INVALID_STATE);
    CHECK_EQ(stops, 0);
    gate.released = true;
    starter.join();

    CHECK_EQ(start_result, ERROR_NONE);
    CHECK_EQ(service_manager_stop(manifest.id), ERROR_NONE);
    CHECK_EQ(stops, 1);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_NONE);
}

TEST_CASE("A service can't be stopped, started or removed while it stops") {
    static Gate gate;
    static std::atomic<int> stops = 0;
    static const ServiceManifest manifest = {
        .id = "slow-stop-test",
        .create_service = test_create_service,
        .destroy_service = test_destroy_service,
        .on_start = nullptr,
        .on_stop = [](ServiceInstance*, void*) { stops++; gate.pass(); }
    };
    REQUIRE_EQ(service_manager_add(&manifest, true), ERROR_NONE);

    error_t stop_result = ERROR_UNDEFINED;
    TestThread stopper([&stop_result] { stop_result = service_manager_stop(manifest.id); });
    CHECK(gate.awaitEntered());
    CHECK_EQ(service_manager_get_state(manifest.id), SERVICE_STATE_STOPPING);
    std::atomic<bool> second_stop_done = false;
    error_t second_stop_result = ERROR_UNDEFINED;
    TestThread second_stopper([&] {
        second_stop_result = service_manager_stop(manifest.id);
        second_stop_done = true;
    });
    for (int i = 0; i < 200 && !second_stop_done; i++) {
        delay_millis(1);
    }
    const bool refused = second_stop_done;
    CHECK(refused);
    CHECK_EQ(stops, 1);
    // Two stops that both continue delete the instance twice
    REQUIRE(refused);
    second_stopper.join();
    CHECK_EQ(second_stop_result, ERROR_INVALID_STATE);
    CHECK_EQ(service_manager_start(manifest.id), ERROR_INVALID_STATE);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_INVALID_STATE);
    gate.released = true;
    stopper.join();

    CHECK_EQ(stop_result, ERROR_NONE);
    CHECK_EQ(service_manager_get_state(manifest.id), SERVICE_STATE_STOPPED);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_NONE);
}

TEST_CASE("A service remains stopping until its data is destroyed") {
    static Gate gate;
    static const ServiceManifest manifest = {
        .id = "slow-destroy-test",
        .create_service = test_create_service,
        .destroy_service = [](const ServiceManifest*, void*) { gate.pass(); },
        .on_start = nullptr,
        .on_stop = nullptr
    };
    REQUIRE_EQ(service_manager_add(&manifest, true), ERROR_NONE);

    TestThread stopper([] { service_manager_stop(manifest.id); });
    CHECK(gate.awaitEntered());
    CHECK_EQ(service_manager_get_state(manifest.id), SERVICE_STATE_STOPPING);
    CHECK_EQ(service_manager_find_instance(manifest.id), nullptr);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_INVALID_STATE);
    gate.released = true;
    stopper.join();

    CHECK_EQ(service_manager_get_state(manifest.id), SERVICE_STATE_STOPPED);
    service_manager_remove(manifest.id);
}

TEST_CASE("create_service and destroy_service can use the service manager") {
    static ServiceState create_state;
    static ServiceState destroy_state;
    static const ServiceManifest manifest = {
        .id = "nested-lookup-test",
        .create_service = [](const ServiceManifest* self) -> void* { create_state = service_manager_get_state(self->id); return nullptr; },
        .destroy_service = [](const ServiceManifest* self, void*) { destroy_state = service_manager_get_state(self->id); },
        .on_start = nullptr,
        .on_stop = nullptr
    };
    REQUIRE_EQ(service_manager_add(&manifest, true), ERROR_NONE);
    CHECK_EQ(create_state, SERVICE_STATE_STARTING);
    CHECK_EQ(service_manager_stop(manifest.id), ERROR_NONE);
    CHECK_EQ(destroy_state, SERVICE_STATE_STOPPING);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_NONE);
}

TEST_CASE("A service can be started, stopped and queried from several tasks") {
    static std::atomic<int> alive = 0;
    static std::atomic<int> most_alive = 0;
    static const ServiceManifest manifest = {
        .id = "concurrent-test",
        .create_service = [](const ServiceManifest*) -> void* {
            const int count = ++alive;
            if (count > most_alive) {
                most_alive = count;
            }
            taskYIELD();
            return nullptr;
        },
        .destroy_service = [](const ServiceManifest*, void*) { taskYIELD(); alive--; },
        .on_start = [](ServiceInstance*, void*) { taskYIELD(); return ERROR_NONE; },
        .on_stop = [](ServiceInstance*, void*) { taskYIELD(); }
    };
    REQUIRE_EQ(service_manager_add(&manifest, false), ERROR_NONE);

    std::atomic<int> starts = 0;
    std::atomic<int> stops = 0;
    std::vector<std::unique_ptr<TestThread>> threads;
    for (int i = 0; i < 6; i++) {
        threads.push_back(std::make_unique<TestThread>([&starts, &stops, i] {
            for (int round = 0; round < 2000; round++) {
                if (i % 3 == 0) {
                    starts += service_manager_start(manifest.id) == ERROR_NONE;
                } else if (i % 3 == 1) {
                    stops += service_manager_stop(manifest.id) == ERROR_NONE;
                } else {
                    service_manager_get_state(manifest.id);
                }
                taskYIELD();
            }
        }));
    }
    for (auto& thread : threads) {
        thread->join();
    }
    stops += service_manager_stop(manifest.id) == ERROR_NONE;

    CHECK_EQ(starts, stops);
    CHECK_EQ(alive, 0);
    CHECK_EQ(most_alive, 1);
    CHECK_EQ(service_manager_remove(manifest.id), ERROR_NONE);
}
