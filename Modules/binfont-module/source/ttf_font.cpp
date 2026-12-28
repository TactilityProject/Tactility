// SPDX-License-Identifier: Apache-2.0
#include <ttf_font.h>

#include <cstring>

namespace {

constexpr uint32_t DIRECTORY_HEADER_SIZE = 12;
constexpr uint32_t DIRECTORY_ENTRY_SIZE = 16;
constexpr uint32_t GLYPH_HEADER_SIZE = 10;
// Limits of the OpenType specification
constexpr uint32_t MIN_UNITS_PER_EM = 16;
constexpr uint32_t MAX_UNITS_PER_EM = 16384;
// Limits for composite glyphs, which can refer to themselves in a damaged file
constexpr uint32_t MAX_COMPONENT_DEPTH = 8;
constexpr uint32_t MAX_COMPONENTS = 256;
constexpr uint32_t MAX_POINTS = 0xFFFF;

struct Table {
    uint32_t offset;
    uint32_t size;
};

bool is_inside(const TtfFont& font, uint64_t offset, uint64_t size) {
    return offset + size <= font.size;
}

bool has_tag(const TtfFont& font, uint64_t offset, const char* tag) {
    return is_inside(font, offset, 4) && memcmp(font.data + offset, tag, 4) == 0;
}

/** Finds the first table with the tag, like stb_truetype does */
bool find_table(const TtfFont& font, const char* tag, Table& table) {
    const uint32_t count = ttf_font_read_u16(font, static_cast<uint64_t>(font.offset) + 4);
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t entry = static_cast<uint64_t>(font.offset) + DIRECTORY_HEADER_SIZE + i * DIRECTORY_ENTRY_SIZE;
        if (has_tag(font, entry, tag)) {
            table = { ttf_font_read_u32(font, entry + 8), ttf_font_read_u32(font, entry + 12) };
            return table.offset != 0;
        }
    }
    return false;
}

bool find_table(const TtfFont& font, const char* tag, uint64_t minimum_size, Table& table) {
    return find_table(font, tag, table) && table.size >= minimum_size;
}

/** Sets the offset of the first font in the file */
bool find_font(TtfFont& font) {
    font.offset = 0;
    if (has_tag(font, 0, "ttcf")) {
        const uint32_t version = ttf_font_read_u32(font, 4);
        if ((version != 0x00010000 && version != 0x00020000) || ttf_font_read_u32(font, 8) == 0 || !is_inside(font, 12, 4)) {
            return false;
        }
        font.offset = ttf_font_read_u32(font, 12);
        if (font.offset > INT32_MAX) {
            return false;
        }
    }
    const uint32_t version = ttf_font_read_u32(font, font.offset);
    return version == 0x00010000 || has_tag(font, font.offset, "true");
}

bool has_valid_directory(const TtfFont& font) {
    if (!is_inside(font, font.offset, DIRECTORY_HEADER_SIZE)) {
        return false;
    }
    const uint32_t count = ttf_font_read_u16(font, static_cast<uint64_t>(font.offset) + 4);
    const uint64_t entries = static_cast<uint64_t>(font.offset) + DIRECTORY_HEADER_SIZE;
    if (!is_inside(font, entries, static_cast<uint64_t>(count) * DIRECTORY_ENTRY_SIZE)) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t entry = entries + i * DIRECTORY_ENTRY_SIZE;
        if (!is_inside(font, ttf_font_read_u32(font, entry + 8), ttf_font_read_u32(font, entry + 12))) {
            return false;
        }
    }
    return true;
}

struct Outline {
    uint32_t points;
    uint32_t components;
};

/** Reads the outline of a simple glyph in the same way as stb_truetype */
bool is_simple_glyph_valid(const TtfFont& font, uint64_t position, uint64_t end, uint32_t contour_count, Outline& outline) {
    const uint64_t contour_ends = position;
    position += contour_count * 2;
    if (position + 2 > end) {
        return false;
    }
    position += 2 + ttf_font_read_u16(font, position);

    uint32_t point_count = 0;
    for (uint32_t i = 0; i < contour_count; i++) {
        const uint32_t next = ttf_font_read_u16(font, contour_ends + i * 2) + 1;
        if (next <= point_count) {
            return false;
        }
        point_count = next;
    }
    outline.points += point_count;
    if (outline.points > MAX_POINTS) {
        return false;
    }

    uint64_t coordinates_size = 0;
    uint32_t contour = 0;
    uint32_t contour_start = 0;
    uint32_t point = 0;
    while (point < point_count) {
        if (position >= end) {
            return false;
        }
        const uint8_t flags = font.data[position++];
        uint32_t repeat = 1;
        if (flags & 8) {
            if (position >= end) {
                return false;
            }
            repeat += font.data[position++];
        }
        const uint32_t x_size = (flags & 2) ? 1 : ((flags & 16) ? 0 : 2);
        const uint32_t y_size = (flags & 4) ? 1 : ((flags & 32) ? 0 : 2);
        for (; repeat > 0 && point < point_count; repeat--, point++) {
            coordinates_size += x_size + y_size;
            const uint32_t contour_end = ttf_font_read_u16(font, contour_ends + contour * 2);
            // stb_truetype reads the point after the first one of a contour that starts off the curve
            if (point == contour_start && point == contour_end && !(flags & 1)) {
                return false;
            }
            if (point == contour_end) {
                contour++;
                contour_start = point + 1;
            }
        }
    }
    return position + coordinates_size <= end;
}

bool is_outline_valid(const TtfFont& font, uint32_t glyph, uint32_t depth, Outline& outline);

bool is_composite_glyph_valid(const TtfFont& font, uint64_t position, uint64_t end, uint32_t depth, Outline& outline) {
    if (depth >= MAX_COMPONENT_DEPTH) {
        return false;
    }
    bool more = true;
    while (more) {
        if (++outline.components > MAX_COMPONENTS || position + 4 > end) {
            return false;
        }
        const uint32_t flags = ttf_font_read_u16(font, position);
        const uint32_t glyph = ttf_font_read_u16(font, position + 2);
        // stb_truetype can't place a component by matching points
        if (!(flags & 2)) {
            return false;
        }
        position += (flags & 1) ? 8 : 6;
        if (flags & 8) {
            position += 2;
        } else if (flags & 64) {
            position += 4;
        } else if (flags & 128) {
            position += 8;
        }
        if (position > end || !is_outline_valid(font, glyph, depth + 1, outline)) {
            return false;
        }
        more = (flags & 32) != 0;
    }
    return true;
}

bool is_outline_valid(const TtfFont& font, uint32_t glyph, uint32_t depth, Outline& outline) {
    if (glyph >= font.glyph_count) {
        return false;
    }
    uint64_t start;
    uint64_t next;
    if (font.has_long_glyph_offsets) {
        start = ttf_font_read_u32(font, font.loca + static_cast<uint64_t>(glyph) * 4);
        next = ttf_font_read_u32(font, font.loca + static_cast<uint64_t>(glyph) * 4 + 4);
    } else {
        start = ttf_font_read_u16(font, font.loca + static_cast<uint64_t>(glyph) * 2) * 2;
        next = ttf_font_read_u16(font, font.loca + static_cast<uint64_t>(glyph) * 2 + 2) * 2;
    }
    if (start == next) {
        return true;
    }
    if (start > next || next > font.glyf_size || next - start < GLYPH_HEADER_SIZE) {
        return false;
    }

    const uint64_t header = font.glyf + start;
    const uint64_t end = font.glyf + next;
    const auto contour_count = static_cast<int16_t>(ttf_font_read_u16(font, header));
    const auto x_min = static_cast<int16_t>(ttf_font_read_u16(font, header + 2));
    const auto y_min = static_cast<int16_t>(ttf_font_read_u16(font, header + 4));
    const auto x_max = static_cast<int16_t>(ttf_font_read_u16(font, header + 6));
    const auto y_max = static_cast<int16_t>(ttf_font_read_u16(font, header + 8));
    if (x_min > x_max || y_min > y_max) {
        return false;
    }
    if (contour_count > 0) {
        return is_simple_glyph_valid(font, header + GLYPH_HEADER_SIZE, end, contour_count, outline);
    }
    return contour_count == 0 || is_composite_glyph_valid(font, header + GLYPH_HEADER_SIZE, end, depth, outline);
}

uint32_t find_glyph_in_segments(const TtfFont& font, uint32_t codepoint) {
    const uint64_t map = font.character_map;
    const uint32_t segment_count = ttf_font_read_u16(font, map + 6) / 2;
    const uint64_t ends = map + 14;
    // Finds the first segment that ends at or after the codepoint
    uint32_t low = 0;
    uint32_t high = segment_count;
    while (low < high) {
        const uint32_t middle = (low + high) / 2;
        if (ttf_font_read_u16(font, ends + middle * 2) < codepoint) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low == segment_count) {
        return 0;
    }
    const uint64_t starts = ends + segment_count * 2 + 2;
    const uint64_t deltas = starts + segment_count * 2;
    const uint64_t range_offset = deltas + segment_count * 2 + low * 2;
    const uint32_t start = ttf_font_read_u16(font, starts + low * 2);
    if (codepoint < start) {
        return 0;
    }
    const uint32_t offset = ttf_font_read_u16(font, range_offset);
    if (offset == 0) {
        return (codepoint + ttf_font_read_u16(font, deltas + low * 2)) & 0xFFFF;
    }
    return ttf_font_read_u16(font, range_offset + offset + (codepoint - start) * 2);
}

/** @param[in] is_shared whether all codepoints of a group have the same glyph (format 13) */
uint32_t find_glyph_in_groups(const TtfFont& font, uint32_t codepoint, bool is_shared) {
    const uint64_t groups = static_cast<uint64_t>(font.character_map) + 16;
    uint32_t low = 0;
    uint32_t high = ttf_font_read_u32(font, groups - 4);
    while (low < high) {
        const uint32_t middle = low + (high - low) / 2;
        const uint64_t group = groups + static_cast<uint64_t>(middle) * 12;
        const uint32_t start = ttf_font_read_u32(font, group);
        if (codepoint < start) {
            high = middle;
        } else if (codepoint > ttf_font_read_u32(font, group + 4)) {
            low = middle + 1;
        } else {
            return ttf_font_read_u32(font, group + 8) + (is_shared ? 0 : codepoint - start);
        }
    }
    return 0;
}

} // namespace

uint32_t ttf_font_read_u16(const TtfFont& font, uint64_t offset) {
    if (!is_inside(font, offset, 2)) {
        return 0;
    }
    const uint8_t* bytes = font.data + offset;
    return static_cast<uint32_t>(bytes[0]) << 8 | bytes[1];
}

uint32_t ttf_font_read_u32(const TtfFont& font, uint64_t offset) {
    if (!is_inside(font, offset, 4)) {
        return 0;
    }
    return ttf_font_read_u16(font, offset) << 16 | ttf_font_read_u16(font, offset + 2);
}

bool ttf_font_open(const uint8_t* data, size_t size, TtfFont& font) {
    font = {};
    font.data = data;
    font.size = size;
    // stb_truetype has offsets in signed integers
    if (size > INT32_MAX || !find_font(font) || !has_valid_directory(font)) {
        return false;
    }

    Table head, maxp, hhea, hmtx, cmap, loca, glyf;
    if (!find_table(font, "head", 54, head) || !find_table(font, "maxp", 6, maxp) || !find_table(font, "hhea", 36, hhea) ||
        !find_table(font, "hmtx", 4, hmtx) || !find_table(font, "cmap", 4, cmap) || !find_table(font, "loca", 0, loca) ||
        !find_table(font, "glyf", 0, glyf)) {
        return false;
    }

    const uint32_t units_per_em = ttf_font_read_u16(font, static_cast<uint64_t>(head.offset) + 18);
    const uint32_t glyph_offset_format = ttf_font_read_u16(font, static_cast<uint64_t>(head.offset) + 50);
    if (units_per_em < MIN_UNITS_PER_EM || units_per_em > MAX_UNITS_PER_EM || glyph_offset_format > 1) {
        return false;
    }
    font.has_long_glyph_offsets = glyph_offset_format == 1;
    font.glyph_count = ttf_font_read_u16(font, static_cast<uint64_t>(maxp.offset) + 4);
    font.loca = loca.offset;
    font.glyf = glyf.offset;
    font.glyf_size = glyf.size;
    if (loca.size < (font.glyph_count + 1) * (font.has_long_glyph_offsets ? 4 : 2)) {
        return false;
    }

    // Glyphs after the last metric only have a side bearing. It isn't used, but stb_truetype reads it.
    const uint32_t metric_count = ttf_font_read_u16(font, static_cast<uint64_t>(hhea.offset) + 34);
    const uint32_t bearing_count = font.glyph_count > metric_count ? font.glyph_count - metric_count : 0;
    if (metric_count == 0 || hmtx.size < metric_count * 4 || !is_inside(font, hmtx.offset, static_cast<uint64_t>(metric_count) * 4 + bearing_count * 2)) {
        return false;
    }

    const uint32_t map_count = ttf_font_read_u16(font, static_cast<uint64_t>(cmap.offset) + 2);
    if (cmap.size < 4 + map_count * 8) {
        return false;
    }

    // Optional, but stb_truetype doesn't check the size
    Table os2;
    return !find_table(font, "OS/2", os2) || is_inside(font, os2.offset, 74);
}

uint32_t ttf_font_find_glyph(const TtfFont& font, uint32_t codepoint) {
    const uint64_t map = font.character_map;
    switch (ttf_font_read_u16(font, map)) {
        case 0:
            // The glyph is the low byte
            return codepoint < 256 && codepoint + 6 < ttf_font_read_u16(font, map + 2) ? ttf_font_read_u16(font, map + 5 + codepoint) & 0xFF : 0;
        case 4:
            return find_glyph_in_segments(font, codepoint);
        case 6: {
            const uint32_t first = ttf_font_read_u16(font, map + 6);
            const uint32_t count = ttf_font_read_u16(font, map + 8);
            return codepoint >= first && codepoint - first < count ? ttf_font_read_u16(font, map + 10 + static_cast<uint64_t>(codepoint - first) * 2) : 0;
        }
        case 12:
            return find_glyph_in_groups(font, codepoint, false);
        case 13:
            return find_glyph_in_groups(font, codepoint, true);
        default:
            return 0;
    }
}

bool ttf_font_is_glyph_valid(const TtfFont& font, uint32_t glyph) {
    Outline outline = {};
    return is_outline_valid(font, glyph, 0, outline);
}
