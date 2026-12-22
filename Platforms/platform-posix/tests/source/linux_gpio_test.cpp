#ifdef __linux__

#include "doctest.h"

#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/drivers/linux_gpio.h>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

static bool wait_for_ready(Device* device, bool ready) {
    for (int waited = 0; device_is_ready(device) != ready && waited < 500; waited++) {
        delay_millis(1);
    }
    return device_is_ready(device) == ready;
}

TEST_CASE("linux_gpio starts and stops a chip that appears and disappears without polling") {
    char folder[] = "/tmp/linux_gpio_test_XXXXXX";
    REQUIRE(mkdtemp(folder) != nullptr);
    const std::string path = std::string(folder) + "/gpiochip0";

    static LinuxGpioConfig config;
    config = { .gpioCount = 8, .path = nullptr };
    config.path = path.c_str();
    static Device device;
    device = { .name = "linux_gpio_test", .config = &config, .parent = nullptr };
    REQUIRE_EQ(device_construct_add(&device, "posix,linux-gpio"), ERROR_NONE);
    device_hotplug_register(&device);
    CHECK_EQ(device_hotplug_poll_once(), ERROR_NONE);
    CHECK_FALSE(device_is_ready(&device));

    // After the fast polls of the boot, the timer polls every second and a change needs 2 polls, so a start within
    // half a second came from the watch
    delay_millis(2100);
    const int fd = open(path.c_str(), O_CREAT | O_RDWR, 0600);
    REQUIRE(fd >= 0);
    close(fd);
    CHECK(wait_for_ready(&device, true));

    // Permissions don't apply to root
    if (geteuid() != 0) {
        CHECK_EQ(chmod(path.c_str(), 0400), 0);
        CHECK(wait_for_ready(&device, false));

        CHECK_EQ(chmod(path.c_str(), 0600), 0);
        CHECK(wait_for_ready(&device, true));
    }

    CHECK_EQ(unlink(path.c_str()), 0);
    CHECK(wait_for_ready(&device, false));

    device_hotplug_unregister(&device);
    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    error_t error;
    for (int tries = 0; (error = device_destruct(&device)) == ERROR_RESOURCE_BUSY && tries < 1000; tries++) {
        delay_millis(1);
    }
    CHECK_EQ(error, ERROR_NONE);
    CHECK_EQ(rmdir(folder), 0);
}

#endif
