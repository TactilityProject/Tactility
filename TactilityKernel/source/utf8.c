// SPDX-License-Identifier: Apache-2.0
#include <tactility/utf8.h>

#include <stddef.h>

bool utf8_next(const char** text, const char* end, uint32_t* out_codepoint) {
    const unsigned char* bytes = (const unsigned char*)*text;
    const unsigned char lead = bytes[0];
    size_t length;
    uint32_t codepoint;
    if (lead < 0x80) {
        *text += 1;
        *out_codepoint = lead;
        return true;
    } else if ((lead & 0xE0) == 0xC0) {
        length = 2;
        codepoint = lead & 0x1FU;
    } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        codepoint = lead & 0x0FU;
    } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        codepoint = lead & 0x07U;
    } else {
        *text += 1;
        *out_codepoint = UTF8_REPLACEMENT_CHARACTER;
        return false;
    }
    const size_t available = (size_t)(end - *text);
    for (size_t i = 1; i < length; i++) {
        if (i >= available || (bytes[i] & 0xC0) != 0x80) {
            *text += i;
            *out_codepoint = UTF8_REPLACEMENT_CHARACTER;
            return false;
        }
        codepoint = (codepoint << 6) | (bytes[i] & 0x3FU);
    }
    *text += length;
    static const uint32_t minimums[] = { 0, 0, 0x80, 0x800, 0x10000 };
    if (codepoint < minimums[length] || (codepoint >= 0xD800 && codepoint <= 0xDFFF) || codepoint > 0x10FFFF) {
        *out_codepoint = UTF8_REPLACEMENT_CHARACTER;
        return false;
    }
    *out_codepoint = codepoint;
    return true;
}
