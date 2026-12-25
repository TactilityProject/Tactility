// SPDX-License-Identifier: Apache-2.0
#pragma once

/** Call these with the LVGL lock held: after taking it, and before giving it. They keep track of who holds it for lvgl_unlock_all(). */
void lvgl_lock_taken(void);
void lvgl_lock_releasing(void);
