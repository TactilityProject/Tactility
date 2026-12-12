// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The codepoint that utf8_next() gives for an invalid sequence */
#define UTF8_REPLACEMENT_CHARACTER 0xFFFDU

/**
 * Decodes the UTF-8 sequence at @a *text and advances @a *text past it.
 * Overlong encodings, surrogates, codepoints beyond U+10FFFF and sequences cut off by @a end are invalid:
 * @a *text then advances past the bytes that were read and @a out_codepoint is UTF8_REPLACEMENT_CHARACTER.
 * @param[in,out] text the position in the text, before @a end
 * @param[in] end the end of the text
 * @param[out] out_codepoint the decoded codepoint
 * @return false when the sequence is invalid
 */
bool utf8_next(const char** text, const char* end, uint32_t* out_codepoint);

#ifdef __cplusplus
}
#endif
