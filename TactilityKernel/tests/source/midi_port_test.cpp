#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/midi.h>
#include <tactility/drivers/midi_port.h>
#include <tactility/kernel_worker.h>
#include <tactility/time.h>

#include <atomic>

namespace {

Driver parentDriver = {
    .name = "midi_port_test_parent",
    .compatible = nullptr,
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .watch = nullptr,
    .internal = nullptr,
};

const MidiApi portApi = {
    .get_info = [](Device*, MidiInfo* out_info) -> error_t {
        *out_info = { .capabilities = MIDI_CAPABILITY_OUTPUT, .input_cable_count = 0, .output_cable_count = 1 };
        return ERROR_NONE;
    },
    .send = [](Device*, uint8_t, const uint8_t*, size_t) -> error_t { return ERROR_NONE; },
};

Driver portDriver = {
    .name = "midi_port_test_port",
    .compatible = nullptr,
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &portApi,
    .device_type = &MIDI_TYPE,
    .watch = nullptr,
    .internal = nullptr,
};

/** Waits until the kernel worker ran everything that was queued before */
void waitForWorker() {
    std::atomic<bool> done { false };
    REQUIRE_EQ(kernel_worker_queue([](void* context) { *static_cast<std::atomic<bool>*>(context) = true; }, &done), ERROR_NONE);
    while (!done) {
        vTaskDelay(1);
    }
}

struct Fixture {
    Device* parent = nullptr;
    MidiPort* port = nullptr;

    Fixture() {
        REQUIRE_EQ(driver_construct_add(&parentDriver), ERROR_NONE);
        REQUIRE_EQ(driver_construct_add(&portDriver), ERROR_NONE);
        REQUIRE_EQ(device_create_child(nullptr, "midi_port_parent", &parentDriver, &parent), ERROR_NONE);
        REQUIRE_EQ(midi_port_create(parent, "midi_port_child", &portDriver, &port), ERROR_NONE);
    }

    ~Fixture() {
        if (port != nullptr) {
            CHECK_EQ(midi_port_free(port), ERROR_NONE);
        }
        // Queued work can hold the port after it was freed
        waitForWorker();
        CHECK_EQ(device_destroy_child(&parent), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&portDriver), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&parentDriver), ERROR_NONE);
    }
};

} // namespace

TEST_CASE("A MIDI port has a device while it is connected") {
    Fixture fixture;
    CHECK_EQ(midi_port_get_device(fixture.port), nullptr);

    midi_port_set_connected(fixture.port, true);
    waitForWorker();
    Device* device = midi_port_get_device(fixture.port);
    REQUIRE_NE(device, nullptr);
    CHECK(device_is_ready(device));
    CHECK_EQ(device_get_type(device), &MIDI_TYPE);
    CHECK_EQ(device_get_parent(device), fixture.parent);
    const uint8_t data[] = { 0xF8 };
    CHECK_EQ(midi_send(device, 0, data, sizeof(data)), ERROR_NONE);

    SUBCASE("a reference doesn't keep the port connected") {
        midi_port_set_connected(fixture.port, false);
        waitForWorker();
        CHECK_EQ(midi_port_get_device(fixture.port), nullptr);
        CHECK_EQ(midi_send(device, 0, data, sizeof(data)), ERROR_INVALID_STATE);
        device_put(device);

        midi_port_set_connected(fixture.port, true);
        waitForWorker();
        device = midi_port_get_device(fixture.port);
        REQUIRE_NE(device, nullptr);
        device_put(device);
    }

    SUBCASE("a disconnect can wait for the device") {
        device_put(device);
        CHECK_EQ(midi_port_disconnect(fixture.port), ERROR_NONE);
        CHECK_EQ(midi_port_get_device(fixture.port), nullptr);
        CHECK_EQ(midi_port_disconnect(fixture.port), ERROR_NONE);
    }

    SUBCASE("freeing a connected port destroys the device") {
        device_put(device);
        CHECK_EQ(midi_port_free(fixture.port), ERROR_NONE);
        fixture.port = nullptr;
        CHECK_EQ(device_get_by_name("midi_port_child", &device), ERROR_NOT_FOUND);
    }
}

TEST_CASE("A MIDI port can be freed while a connection is queued") {
    Fixture fixture;
    for (int i = 0; i < 20; i++) {
        midi_port_set_connected(fixture.port, i % 2 == 0);
    }
    midi_port_set_connected(fixture.port, true);
    CHECK_EQ(midi_port_free(fixture.port), ERROR_NONE);
    fixture.port = nullptr;
    waitForWorker();
    Device* device = nullptr;
    CHECK_EQ(device_get_by_name("midi_port_child", &device), ERROR_NOT_FOUND);
}
