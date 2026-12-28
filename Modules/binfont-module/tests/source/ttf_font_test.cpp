#include "doctest.h"

#include <ttf_font.h>

#include <binfont/generator.h>
#include <tactility/memory.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

struct TableEntry {
    /** Offset of the entry in the table directory */
    size_t position;
    uint32_t offset;
    uint32_t size;
};

Bytes load_ttf() {
    FILE* file = fopen(BINFONT_TEST_TEXT_TTF, "rb");
    REQUIRE(file != nullptr);
    fseek(file, 0, SEEK_END);
    Bytes data(static_cast<size_t>(ftell(file)));
    fseek(file, 0, SEEK_SET);
    REQUIRE(fread(data.data(), 1, data.size(), file) == data.size());
    fclose(file);
    return data;
}

uint32_t read_u32(const Bytes& data, size_t offset) {
    return static_cast<uint32_t>(data[offset]) << 24 | data[offset + 1] << 16 | data[offset + 2] << 8 | data[offset + 3];
}

void write_u16(Bytes& data, size_t offset, uint32_t value) {
    data[offset] = static_cast<uint8_t>(value >> 8);
    data[offset + 1] = static_cast<uint8_t>(value);
}

void write_u32(Bytes& data, size_t offset, uint32_t value) {
    write_u16(data, offset, value >> 16);
    write_u16(data, offset + 2, value & 0xFFFF);
}

std::vector<TableEntry> get_tables(const Bytes& data) {
    std::vector<TableEntry> tables;
    const size_t count = data[4] << 8 | data[5];
    for (size_t i = 0; i < count; i++) {
        const size_t position = 12 + i * 16;
        tables.push_back({ position, read_u32(data, position + 8), read_u32(data, position + 12) });
    }
    return tables;
}

TableEntry get_table(const Bytes& data, const char* tag) {
    for (const auto& table : get_tables(data)) {
        if (memcmp(data.data() + table.position, tag, 4) == 0) {
            return table;
        }
    }
    FAIL("Table is missing");
    return {};
}

error_t generate(const Bytes& ttf) {
    const BinFontGeneratorConfig config = {
        .ttf_path = nullptr,
        .ttf_data = ttf.data(),
        .ttf_size = ttf.size(),
        .size = 14,
        .bpp = 2,
        .codepoints = nullptr,
        .codepoint_count = 0,
    };
    uint8_t* data = nullptr;
    size_t size = 0;
    const error_t error = binfont_generate(&config, &data, &size);
    if (error == ERROR_NONE) {
        memory_free(data);
    }
    return error;
}

/** Makes the character map a format 12 subtable at the end of the file */
void set_character_map(Bytes& ttf, uint32_t group_count, const std::vector<uint32_t>& groups) {
    const auto cmap = get_table(ttf, "cmap");
    while (ttf.size() % 4 != 0) {
        ttf.push_back(0);
    }
    const size_t map = ttf.size();
    ttf.resize(map + 16 + groups.size() * 4);
    write_u16(ttf, map, 12);
    write_u32(ttf, map + 12, group_count);
    for (size_t i = 0; i < groups.size(); i++) {
        write_u32(ttf, map + 16 + i * 4, groups[i]);
    }
    const uint32_t count = ttf[cmap.offset + 2] << 8 | ttf[cmap.offset + 3];
    for (uint32_t i = 0; i < count; i++) {
        write_u32(ttf, cmap.offset + 4 + i * 8 + 4, static_cast<uint32_t>(map - cmap.offset));
    }
}

/** @return the codepoints that the file at a path has, or an empty list on failure */
std::vector<uint32_t> get_codepoints(const Bytes& ttf) {
    const char* path = BINFONT_TEST_TEMP_DIR "/damaged.ttf";
    FILE* file = fopen(path, "wb");
    REQUIRE(file != nullptr);
    REQUIRE(fwrite(ttf.data(), 1, ttf.size(), file) == ttf.size());
    fclose(file);
    uint32_t* codepoints = nullptr;
    size_t count = 0;
    std::vector<uint32_t> result;
    if (binfont_get_ttf_codepoints(path, &codepoints, &count) == ERROR_NONE) {
        result.assign(codepoints, codepoints + count);
        memory_free(codepoints);
    }
    remove(path);
    return result;
}

} // namespace

TEST_CASE("binfont_generate rejects truncated TTF files") {
    const auto ttf = load_ttf();
    REQUIRE_EQ(generate(ttf), ERROR_NONE);
    std::vector<size_t> sizes = { 1, 4, 11, 12, 13, 28 };
    for (const auto& table : get_tables(ttf)) {
        sizes.push_back(table.offset);
        sizes.push_back(table.offset + table.size / 2);
        sizes.push_back(table.offset + table.size - 1);
    }
    for (const size_t size : sizes) {
        CAPTURE(size);
        CHECK_EQ(generate(Bytes(ttf.begin(), ttf.begin() + size)), ERROR_NOT_SUPPORTED);
    }
}

TEST_CASE("binfont_generate rejects tables outside of the TTF file") {
    const auto ttf = load_ttf();
    for (const auto& table : get_tables(ttf)) {
        for (const uint32_t value : { 0xFFFFFFFFu, 0x7FFFFFFFu, static_cast<uint32_t>(ttf.size()) }) {
            CAPTURE(value);
            auto damaged = ttf;
            write_u32(damaged, table.position + 8, value);
            CHECK_EQ(generate(damaged), ERROR_NOT_SUPPORTED);
            damaged = ttf;
            write_u32(damaged, table.position + 12, value);
            CHECK_EQ(generate(damaged), ERROR_NOT_SUPPORTED);
        }
    }
}

TEST_CASE("binfont_generate requires the tables of a TrueType font") {
    const auto ttf = load_ttf();
    for (const char* tag : { "head", "maxp", "hhea", "hmtx", "cmap", "loca", "glyf" }) {
        CAPTURE(tag);
        auto damaged = ttf;
        damaged[get_table(ttf, tag).position] = 'X';
        CHECK_EQ(generate(damaged), ERROR_NOT_SUPPORTED);
    }
}

TEST_CASE("binfont_generate rejects header values that don't fit the tables") {
    const auto ttf = load_ttf();
    auto damaged = ttf;
    write_u16(damaged, get_table(ttf, "maxp").offset + 4, 0xFFFF);
    CHECK_EQ(generate(damaged), ERROR_NOT_SUPPORTED);

    for (const uint32_t metrics : { 0u, 0xFFFFu }) {
        damaged = ttf;
        write_u16(damaged, get_table(ttf, "hhea").offset + 34, metrics);
        CHECK_EQ(generate(damaged), ERROR_NOT_SUPPORTED);
    }

    for (const uint32_t units_per_em : { 0u, 1u, 0xFFFFu }) {
        damaged = ttf;
        write_u16(damaged, get_table(ttf, "head").offset + 18, units_per_em);
        CHECK_EQ(generate(damaged), ERROR_NOT_SUPPORTED);
    }
}

TEST_CASE("binfont_generate leaves out damaged glyphs") {
    auto ttf = load_ttf();
    const auto glyf = get_table(ttf, "glyf");
    // The first half of the glyphs is damaged
    std::fill_n(ttf.begin() + glyf.offset, glyf.size / 2, 0xFF);
    CHECK_EQ(generate(ttf), ERROR_NONE);
}

TEST_CASE("ttf_font_is_glyph_valid rejects glyphs that refer to themselves") {
    auto ttf = load_ttf();
    TtfFont font;
    REQUIRE(ttf_font_open(ttf.data(), ttf.size(), font));
    const uint32_t entry_size = font.has_long_glyph_offsets ? 4 : 2;
    auto get_offset = [&](uint32_t glyph) {
        const uint64_t entry = font.loca + static_cast<uint64_t>(glyph) * entry_size;
        return font.has_long_glyph_offsets ? ttf_font_read_u32(font, entry) : ttf_font_read_u16(font, entry) * 2;
    };
    uint32_t glyph = 1;
    while (get_offset(glyph + 1) - get_offset(glyph) < 32) {
        glyph++;
        REQUIRE(glyph + 1 < font.glyph_count);
    }
    REQUIRE(ttf_font_is_glyph_valid(font, glyph));

    // A composite glyph with one component: itself
    const size_t position = font.glyf + get_offset(glyph);
    write_u16(ttf, position, 0xFFFF);
    write_u16(ttf, position + 10, 2);
    write_u16(ttf, position + 12, glyph);
    CHECK_FALSE(ttf_font_is_glyph_valid(font, glyph));
    // A component that is empty or valid is fine
    write_u16(ttf, position + 12, glyph + 1);
    CHECK_EQ(ttf_font_is_glyph_valid(font, glyph), ttf_font_is_glyph_valid(font, glyph + 1));
    CHECK_FALSE(ttf_font_is_glyph_valid(font, font.glyph_count));
}

TEST_CASE("ttf_font_find_glyph finds the shared glyph of a format 13 group") {
    auto ttf = load_ttf();
    set_character_map(ttf, 1, { 0x41, 0x43, 5 });
    TtfFont font = {};
    REQUIRE(ttf_font_open(ttf.data(), ttf.size(), font));
    font.character_map = static_cast<uint32_t>(ttf.size() - 28);
    CHECK_EQ(ttf_font_find_glyph(font, 0x43), 7);
    write_u16(ttf, font.character_map, 13);
    CHECK_EQ(ttf_font_find_glyph(font, 0x41), 5);
    CHECK_EQ(ttf_font_find_glyph(font, 0x43), 5);
    CHECK_EQ(ttf_font_find_glyph(font, 0x44), 0);
}

TEST_CASE("binfont_get_ttf_codepoints checks the groups of the character map") {
    const auto ttf = load_ttf();
    auto damaged = ttf;
    set_character_map(damaged, 2, { 0x41, 0x43, 1, 0x50, 0x50, 4 });
    CHECK_EQ(get_codepoints(damaged), std::vector<uint32_t> { 0x41, 0x42, 0x43, 0x50 });

    // 12 bytes per group is 8 bytes in 32-bit arithmetic
    damaged = ttf;
    set_character_map(damaged, 0x15555556, { 0x41, 0x43, 1 });
    CHECK(get_codepoints(damaged).empty());

    // Overlapping groups don't repeat codepoints
    damaged = ttf;
    set_character_map(damaged, 3, { 0x41, 0x43, 1, 0x41, 0x44, 1, 0x20, 0x30, 1 });
    CHECK_EQ(get_codepoints(damaged), std::vector<uint32_t> { 0x41, 0x42, 0x43, 0x44 });
}
