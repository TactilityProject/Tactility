#include "doctest.h"

#include <lvgl/LvglLock.hpp>

extern int lvgl_lock_depth;

TEST_CASE("LvglLock should hold the LVGL lock until the end of its scope") {
    const int depth = lvgl_lock_depth;
    {
        tt::LvglLock lock;
        CHECK_EQ(lvgl_lock_depth, depth + 1);
        {
            tt::LvglLock nested;
            CHECK_EQ(lvgl_lock_depth, depth + 2);
        }
        CHECK_EQ(lvgl_lock_depth, depth + 1);
    }
    CHECK_EQ(lvgl_lock_depth, depth);
}
