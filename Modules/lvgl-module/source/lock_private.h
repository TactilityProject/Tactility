// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

/**
 * Sets whether lvgl_try_lock() can succeed. Call it with the LVGL lock held:
 * right after lv_init(), and right before lv_deinit().
 */
void lvgl_lock_set_running(bool running);
