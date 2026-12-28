// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl/lvgl.h>

namespace tt {

/** Holds the LVGL lock for as long as this object exists. The lock is recursive. */
class [[nodiscard]] LvglLock final {

public:

    LvglLock() { lvgl_lock(); }
    ~LvglLock() { lvgl_unlock(); }

    LvglLock(const LvglLock&) = delete;
    LvglLock& operator=(const LvglLock&) = delete;
};

} // namespace tt
