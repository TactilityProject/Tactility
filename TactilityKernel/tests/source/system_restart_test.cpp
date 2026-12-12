#include "doctest.h"

// Tests the deprecated API
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

#include <tactility/system_restart.h>

static int restart_count = 0;

static void count_restart() {
    restart_count++;
}

TEST_CASE("system_restart calls the function that is set") {
    system_restart_set_function(nullptr);
    CHECK_FALSE(system_restart_is_supported());
    CHECK_EQ(system_restart(), ERROR_NOT_SUPPORTED);

    restart_count = 0;
    system_restart_set_function(count_restart);
    CHECK(system_restart_is_supported());
    CHECK_EQ(system_restart(), ERROR_NONE);
    CHECK_EQ(restart_count, 1);

    system_restart_set_function(nullptr);
    CHECK_FALSE(system_restart_is_supported());
}
