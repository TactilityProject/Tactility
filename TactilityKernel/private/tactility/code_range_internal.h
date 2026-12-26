// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/code_range.h>

#ifdef __cplusplus
extern "C" {
#endif

size_t timer_disarm_range(const struct CodeRange* range, uint32_t owner);
void timer_release_disarmed(uint32_t owner);

size_t event_disarm_range(const struct CodeRange* range, uint32_t owner);
void event_release_disarmed(uint32_t owner);

#ifdef __cplusplus
}
#endif
