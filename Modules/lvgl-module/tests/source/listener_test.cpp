// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <lvgl/listener.h>
#include <lvgl/listener_private.h>

namespace {

struct Counts {
    int started = 0;
    int stopping = 0;
};

LvglListener createListener(Counts& counts) {
    return {
        .on_started = [](void* context) { static_cast<Counts*>(context)->started++; },
        .on_stopping = [](void* context) { static_cast<Counts*>(context)->stopping++; },
        .context = &counts
    };
}

}

TEST_CASE("A listener that is added before LVGL starts follows every start and stop") {
    Counts counts;
    LvglListener listener = createListener(counts);
    REQUIRE_EQ(lvgl_listener_add(&listener), ERROR_NONE);
    CHECK_EQ(counts.started, 0);

    lvgl_listeners_notify_started();
    CHECK_EQ(counts.started, 1);
    lvgl_listeners_notify_stopping();
    CHECK_EQ(counts.stopping, 1);
    lvgl_listeners_notify_started();
    CHECK_EQ(counts.started, 2);
    lvgl_listeners_notify_stopping();
    CHECK_EQ(counts.stopping, 2);

    // LVGL isn't running, so there is nothing to clean up
    CHECK_EQ(lvgl_listener_remove(&listener), ERROR_NONE);
    CHECK_EQ(counts.stopping, 2);
    lvgl_listeners_notify_started();
    CHECK_EQ(counts.started, 2);
    lvgl_listeners_notify_stopping();
}

TEST_CASE("A listener that is added and removed while LVGL runs is called right away") {
    lvgl_listeners_notify_started();
    Counts counts;
    LvglListener listener = createListener(counts);
    REQUIRE_EQ(lvgl_listener_add(&listener), ERROR_NONE);
    CHECK_EQ(counts.started, 1);
    CHECK_EQ(lvgl_listener_add(&listener), ERROR_INVALID_STATE);
    CHECK_EQ(counts.started, 1);

    CHECK_EQ(lvgl_listener_remove(&listener), ERROR_NONE);
    CHECK_EQ(counts.stopping, 1);
    CHECK_EQ(lvgl_listener_remove(&listener), ERROR_NOT_FOUND);
    CHECK_EQ(counts.stopping, 1);
    lvgl_listeners_notify_stopping();
    CHECK_EQ(counts.stopping, 1);
}
