// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>

#include <esp_lcd_st77922.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const st77922_lcd_init_cmd_t ST77922_INIT_COMMANDS[];
extern const size_t ST77922_INIT_COMMANDS_COUNT;

#ifdef __cplusplus
}
#endif
