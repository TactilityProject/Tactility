// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

/**
 * A TrueType file of which the tables were checked.
 * stb_truetype doesn't check offsets, so these functions decide which files and glyphs are safe to pass to it.
 */
struct TtfFont {
    const uint8_t* data;
    size_t size;
    /** Offset of the font in the file, which isn't 0 for a collection */
    uint32_t offset;
    uint32_t glyph_count;
    bool has_long_glyph_offsets;
    uint32_t loca;
    uint32_t glyf;
    uint32_t glyf_size;
    /** Offset of the character map subtable, to be set by the caller. Any value is safe. */
    uint32_t character_map;
};

/**
 * Checks the table directory and all tables that stb_truetype reads.
 * @param[out] font refers to @a data
 * @return false when the file is damaged, or when it doesn't have TrueType outlines
 */
bool ttf_font_open(const uint8_t* data, size_t size, TtfFont& font);

/** @return a big endian number, or 0 when it's not inside the file */
uint32_t ttf_font_read_u16(const TtfFont& font, uint64_t offset);
uint32_t ttf_font_read_u32(const TtfFont& font, uint64_t offset);

/** @return the glyph of a codepoint in the character map (format 0, 4, 6, 12 or 13), or 0 when there is none */
uint32_t ttf_font_find_glyph(const TtfFont& font, uint32_t codepoint);

/** @return true when the outline of the glyph and its components can be read. It can be empty. */
bool ttf_font_is_glyph_valid(const TtfFont& font, uint32_t glyph);
