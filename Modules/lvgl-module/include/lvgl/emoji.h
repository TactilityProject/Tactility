// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * The emojis that the text fonts can show, in the order of the emoji dialog.
 * Tactility/Fonts/generate.py reads this list to create the emoji TTF subset.
 */
extern const uint32_t lvgl_emoji_codepoints[];
extern const size_t lvgl_emoji_codepoint_count;

/** The lower case English name of each emoji, in the order of lvgl_emoji_codepoints */
extern const char* const lvgl_emoji_names[];

#ifdef __cplusplus
}
#endif
