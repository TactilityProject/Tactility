// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <tactility/std/string.hpp>

#include <cstddef>
#include <cstdint>

namespace tt::app::automatron {

/**
 * Decodes the escape sequence that starts at the backslash at text[position]: \n, \uXXXX or a literal character.
 * @return the position after the sequence
 */
inline size_t appendEscape(const char* text, size_t position, std::string& out) {
    const char kind = text[position + 1];
    if (kind == 'n') {
        out += '\n';
        return position + 2;
    }
    if (kind == 'u') {
        uint32_t codepoint = 0;
        size_t digits = 0;
        for (; digits < 4; digits++) {
            const char c = text[position + 2 + digits];
            const int value = (c >= '0' && c <= '9') ? c - '0' :
                (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (value < 0) {
                break;
            }
            codepoint = codepoint * 16 + static_cast<uint32_t>(value);
        }
        if (digits == 4) {
            if (codepoint < 0x80) {
                out += static_cast<char>(codepoint);
            } else if (codepoint < 0x800) {
                out += static_cast<char>(0xC0 | (codepoint >> 6));
                out += static_cast<char>(0x80 | (codepoint & 0x3F));
            } else {
                out += static_cast<char>(0xE0 | (codepoint >> 12));
                out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (codepoint & 0x3F));
            }
            return position + 6;
        }
    }
    out += kind;
    return position + 2;
}

} // namespace tt::app::automatron
