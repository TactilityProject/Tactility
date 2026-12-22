#include "doctest.h"

#include <tactility/concurrent/thread.h>
#include <tactility/device.h>

#include <cstring>
#include <vector>

namespace {

struct Visit {
    Device* toRemove = nullptr;
    std::vector<Device*> visited;
};

bool removeOther(Device* device, void* context) {
    auto* visit = static_cast<Visit*>(context);
    visit->visited.push_back(device);
    if (visit->toRemove != nullptr && device != visit->toRemove) {
        CHECK_EQ(device_destroy(visit->toRemove), ERROR_NONE);
        visit->toRemove = nullptr;
    }
    return true;
}

bool contains(const std::vector<Device*>& devices, const Device* device) {
    for (const auto* entry : devices) {
        if (entry == device) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("device_for_each skips a device that a callback removed, and keeps its memory until the iteration ends") {
    Device* first = nullptr;
    Device* second = nullptr;
    REQUIRE_EQ(device_create(nullptr, "for_each_first", nullptr, 0, &first), ERROR_NONE);
    REQUIRE_EQ(device_add(first), ERROR_NONE);
    REQUIRE_EQ(device_create(nullptr, "for_each_second", nullptr, 0, &second), ERROR_NONE);
    REQUIRE_EQ(device_add(second), ERROR_NONE);

    // The first callback removes and releases the other device
    Visit visit;
    visit.toRemove = second;
    device_for_each(&visit, removeOther);
    CHECK(contains(visit.visited, first));
    CHECK_FALSE(contains(visit.visited, second));

    Device* found = nullptr;
    CHECK_EQ(device_get_by_name("for_each_second", &found), ERROR_NOT_FOUND);
    CHECK_EQ(device_destroy(first), ERROR_NONE);
}

TEST_CASE("device_for_each_child runs its callback while other tasks add and look up devices") {
    Device* parent = nullptr;
    REQUIRE_EQ(device_create(nullptr, "for_each_parent", nullptr, 0, &parent), ERROR_NONE);
    REQUIRE_EQ(device_add(parent), ERROR_NONE);
    Device* child = nullptr;
    REQUIRE_EQ(device_create(parent, "for_each_child", nullptr, 0, &child), ERROR_NONE);
    REQUIRE_EQ(device_add(child), ERROR_NONE);

    int visited = 0;
    device_for_each_child(parent, &visited, [](Device*, void* context) {
        // Another task needs the ledger and the lock of the parent
        auto* thread = thread_alloc_full(
            "for_each_add",
            4096,
            [](void*) {
                Device* device = nullptr;
                if (device_create(nullptr, "for_each_added", nullptr, 0, &device) != ERROR_NONE || device_add(device) != ERROR_NONE) {
                    return static_cast<int32_t>(ERROR_RESOURCE);
                }
                Device* found = nullptr;
                error_t error = device_get_by_name("for_each_parent", &found);
                if (error == ERROR_NONE) {
                    device_put(found);
                }
                const error_t destroy_error = device_destroy(device);
                return static_cast<int32_t>(error != ERROR_NONE ? error : destroy_error);
            },
            nullptr,
            -1
        );
        REQUIRE(thread != nullptr);
        CHECK_EQ(thread_start(thread), ERROR_NONE);
        CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(2000), 1), ERROR_NONE);
        CHECK_EQ(thread_get_return_code(thread), ERROR_NONE);
        thread_free(thread);
        (*static_cast<int*>(context))++;
        return true;
    });
    CHECK_EQ(visited, 1);

    CHECK_EQ(device_destroy(child), ERROR_NONE);
    CHECK_EQ(device_destroy(parent), ERROR_NONE);
}

TEST_CASE("device_for_each stops when the callback returns false") {
    Device* first = nullptr;
    Device* second = nullptr;
    REQUIRE_EQ(device_create(nullptr, "for_each_typed_first", nullptr, 0, &first), ERROR_NONE);
    REQUIRE_EQ(device_add(first), ERROR_NONE);
    REQUIRE_EQ(device_create(nullptr, "for_each_typed_second", nullptr, 0, &second), ERROR_NONE);
    REQUIRE_EQ(device_add(second), ERROR_NONE);

    int visited = 0;
    device_for_each(&visited, [](Device* device, void* context) {
        if (std::strncmp(device->name, "for_each_typed_", 15) != 0) {
            return true;
        }
        (*static_cast<int*>(context))++;
        return false;
    });
    CHECK_EQ(visited, 1);

    CHECK_EQ(device_destroy(first), ERROR_NONE);
    CHECK_EQ(device_destroy(second), ERROR_NONE);
}
