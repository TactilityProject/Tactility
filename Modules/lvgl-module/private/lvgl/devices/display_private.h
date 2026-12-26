// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ESP_PLATFORM
typedef void* (*LvglDisplayAllocFn)(size_t size_bytes, bool prefer_external_ram);
void lvgl_display_set_buffer_allocator(LvglDisplayAllocFn allocator);
#endif

#ifdef __cplusplus
}
#endif
