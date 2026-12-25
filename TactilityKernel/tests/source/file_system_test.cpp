#include "doctest.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/filesystem/file_system.h>

static int mount_called = 0;
static int unmount_called = 0;
static bool mounted_state = false;
static error_t mount_result = ERROR_NONE;
static error_t unmount_result = ERROR_NONE;

static error_t test_mount(void*) {
    mount_called++;
    mounted_state = true;
    return mount_result;
}

static error_t test_unmount(void*) {
    unmount_called++;
    mounted_state = false;
    return unmount_result;
}

static bool test_is_mounted(void*) {
    return mounted_state;
}

static error_t test_get_path(void* data, char* out_path, size_t out_path_size) {
    const char* path = static_cast<const char*>(data);
    if (std::strlen(path) + 1 > out_path_size) {
        return ERROR_BUFFER_OVERFLOW;
    }
    std::strcpy(out_path, path);
    return ERROR_NONE;
}

static const FileSystemApi test_api = {
    .mount = test_mount,
    .unmount = test_unmount,
    .is_mounted = test_is_mounted,
    .get_path = test_get_path
};

static void reset_counters() {
    mount_called = 0;
    unmount_called = 0;
    mounted_state = false;
    mount_result = ERROR_NONE;
    unmount_result = ERROR_NONE;
}

TEST_CASE("file_system_mount/unmount delegate to the api and reflect is_mounted state") {
    reset_counters();
    char path_data[] = "some/path";
    FileSystem* fs = file_system_add("path_data", &test_api, path_data);

    CHECK_EQ(file_system_is_mounted(fs), false);
    CHECK_EQ(file_system_mount(fs), ERROR_NONE);
    CHECK_EQ(mount_called, 1);
    CHECK_EQ(file_system_is_mounted(fs), true);

    CHECK_EQ(file_system_unmount(fs), ERROR_NONE);
    CHECK_EQ(unmount_called, 1);
    CHECK_EQ(file_system_is_mounted(fs), false);

    file_system_remove(fs);
}

TEST_CASE("file_system_mount propagates api failure without changing state on its own") {
    reset_counters();
    mount_result = ERROR_RESOURCE;
    char path_data[] = "some/path";
    FileSystem* fs = file_system_add("path_data", &test_api, path_data);

    CHECK_EQ(file_system_mount(fs), ERROR_RESOURCE);
    // The fake api still flips mounted_state; file_system itself has no independent state,
    // it always defers to the api's is_mounted().
    CHECK_EQ(file_system_is_mounted(fs), true);

    mounted_state = false;
    file_system_remove(fs);
}

TEST_CASE("file_system_get_path forwards to the api with the caller's buffer size") {
    reset_counters();
    char path_data[] = "mount/point";
    FileSystem* fs = file_system_add("path_data", &test_api, path_data);

    char small_buffer[4];
    CHECK_EQ(file_system_get_path(fs, small_buffer, sizeof(small_buffer)), ERROR_BUFFER_OVERFLOW);

    char big_buffer[32];
    CHECK_EQ(file_system_get_path(fs, big_buffer, sizeof(big_buffer)), ERROR_NONE);
    CHECK_EQ(std::strcmp(big_buffer, "mount/point"), 0);

    file_system_remove(fs);
}

TEST_CASE("file_system_set_owner/get_owner round-trip and default to null") {
    reset_counters();
    char path_data[] = "some/path";
    FileSystem* fs = file_system_add("path_data", &test_api, path_data);

    CHECK_EQ(file_system_get_owner(fs), nullptr);

    auto* fake_owner = reinterpret_cast<Device*>(0x1234);
    file_system_set_owner(fs, fake_owner);
    CHECK_EQ(file_system_get_owner(fs), fake_owner);

    file_system_set_owner(fs, nullptr);
    CHECK_EQ(file_system_get_owner(fs), nullptr);

    file_system_remove(fs);
}

TEST_CASE("file_system_for_each visits every registered file system") {
    reset_counters();
    char path_a[] = "a";
    char path_b[] = "b";
    char path_c[] = "c";
    FileSystem* fs_a = file_system_add("a", &test_api, path_a);
    FileSystem* fs_b = file_system_add("b", &test_api, path_b);
    FileSystem* fs_c = file_system_add("c", &test_api, path_c);

    std::vector<FileSystem*> visited;
    file_system_for_each(&visited, [](FileSystem* fs, void* context) {
        static_cast<std::vector<FileSystem*>*>(context)->push_back(fs);
        return true;
    });

    // Not asserted as an exact total: other code (e.g. a platform module's own start()) may have
    // registered filesystems of its own into this same process-wide ledger before this test ran.
    CHECK(std::find(visited.begin(), visited.end(), fs_a) != visited.end());
    CHECK(std::find(visited.begin(), visited.end(), fs_b) != visited.end());
    CHECK(std::find(visited.begin(), visited.end(), fs_c) != visited.end());

    file_system_remove(fs_a);
    file_system_remove(fs_b);
    file_system_remove(fs_c);
}

TEST_CASE("file_system_for_each stops early when the callback returns false") {
    reset_counters();
    char path_a[] = "a";
    char path_b[] = "b";
    FileSystem* fs_a = file_system_add("a", &test_api, path_a);
    FileSystem* fs_b = file_system_add("b", &test_api, path_b);

    int visit_count = 0;
    file_system_for_each(&visit_count, [](FileSystem*, void* context) {
        (*static_cast<int*>(context))++;
        return false; // stop after the first entry
    });

    CHECK_EQ(visit_count, 1);

    file_system_remove(fs_a);
    file_system_remove(fs_b);
}

TEST_CASE("file_system_remove drops the file system from subsequent iteration") {
    reset_counters();
    char path_a[] = "a";
    char path_b[] = "b";
    FileSystem* fs_a = file_system_add("a", &test_api, path_a);
    FileSystem* fs_b = file_system_add("b", &test_api, path_b);

    file_system_remove(fs_a);

    std::vector<FileSystem*> visited;
    file_system_for_each(&visited, [](FileSystem* fs, void* context) {
        static_cast<std::vector<FileSystem*>*>(context)->push_back(fs);
        return true;
    });

    // Not asserted as an exact total; see the same note in the "visits every registered file
    // system" test above.
    CHECK(std::find(visited.begin(), visited.end(), fs_a) == visited.end());
    CHECK(std::find(visited.begin(), visited.end(), fs_b) != visited.end());

    file_system_remove(fs_b);
}

TEST_CASE("file_system_find_by_name finds a registered file system by its name, and NULL otherwise") {
    reset_counters();
    char path_a[] = "a";
    char path_b[] = "b";
    FileSystem* fs_a = file_system_add("data", &test_api, path_a);
    FileSystem* fs_b = file_system_add("system", &test_api, path_b);

    CHECK_EQ(file_system_find_by_name("data"), fs_a);
    CHECK_EQ(file_system_find_by_name("system"), fs_b);
    CHECK_EQ(file_system_find_by_name("sdcard"), nullptr);

    file_system_remove(fs_a);
    file_system_remove(fs_b);

    CHECK_EQ(file_system_find_by_name("data"), nullptr);
}

TEST_CASE("file_system_get_name returns the name a file system was registered with") {
    reset_counters();
    char path_data[] = "some/path";
    FileSystem* fs = file_system_add("sdcard", &test_api, path_data);

    CHECK_EQ(std::strcmp(file_system_get_name(fs), "sdcard"), 0);

    file_system_remove(fs);
}

TEST_CASE("file_system_add and file_system_remove wait for an iteration of another task") {
    reset_counters();
    char path_data[] = "some/path";
    FileSystem* listed = file_system_add("listed", &test_api, path_data);

    static std::atomic<bool> iterating;
    static std::atomic<bool> iterated;
    iterating = false;
    iterated = false;
    Thread* thread = thread_alloc_full("fs_iterate", 4096, [](void*) -> int32_t {
        file_system_for_each(nullptr, [](FileSystem*, void*) {
            iterating = true;
            delay_millis(50);
            return false;
        });
        iterated = true;
        return 0;
    }, nullptr, tskNO_AFFINITY);
    REQUIRE_EQ(thread_start(thread), ERROR_NONE);
    while (!iterating) {
        delay_millis(1);
    }

    SUBCASE("add") {
        FileSystem* added = file_system_add("added", &test_api, path_data);
        CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(1000), 1), ERROR_NONE);
        CHECK_EQ(file_system_find_by_name("added"), added);
        file_system_remove(added);
        file_system_remove(listed);
    }
    SUBCASE("remove") {
        file_system_remove(listed);
        CHECK_EQ(thread_join(thread, pdMS_TO_TICKS(1000), 1), ERROR_NONE);
        CHECK_EQ(file_system_find_by_name("listed"), nullptr);
    }
    CHECK(iterated);
    thread_free(thread);
}
