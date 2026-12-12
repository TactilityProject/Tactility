// SPDX-License-Identifier: Apache-2.0
#include <binfont/render.h>

#include <tactility/memory.h>
#include <tactility/utf8.h>

#include <cstring>

namespace {

constexpr size_t STACK_BITMAP_SIZE = 1024;

uint16_t blend_rgb565(uint16_t foreground, uint16_t background, uint8_t alpha) {
    const uint32_t inverse = 255U - alpha;
    const uint32_t r = (((foreground >> 11) & 0x1FU) * alpha + ((background >> 11) & 0x1FU) * inverse + 127U) / 255U;
    const uint32_t g = (((foreground >> 5) & 0x3FU) * alpha + ((background >> 5) & 0x3FU) * inverse + 127U) / 255U;
    const uint32_t b = ((foreground & 0x1FU) * alpha + (background & 0x1FU) * inverse + 127U) / 255U;
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

void draw_glyph(PixelBuffer* buffer, int x, int baselineY, BinFont* font, const BinFontGlyph& glyph, uint16_t color, PixelBufferConversion conversion) {
    const size_t pixel_count = static_cast<size_t>(glyph.width) * glyph.height;
    if (pixel_count == 0) {
        return;
    }

    uint8_t stack_bitmap[STACK_BITMAP_SIZE];
    uint8_t* allocated = nullptr;
    uint8_t* bitmap = stack_bitmap;
    if (pixel_count > sizeof(stack_bitmap)) {
        allocated = static_cast<uint8_t*>(memory_alloc(pixel_count));
        if (allocated == nullptr) {
            return;
        }
        bitmap = allocated;
    }

    if (binfont_get_glyph_bitmap(font, &glyph, bitmap, glyph.width) == ERROR_NONE) {
        const int left = x + glyph.x;
        const int top = baselineY - glyph.y - glyph.height;
        for (int row = 0; row < glyph.height; row++) {
            const uint8_t* line = bitmap + row * glyph.width;
            for (int column = 0; column < glyph.width; column++) {
                const uint8_t alpha = line[column];
                if (alpha == 0) {
                    continue;
                }
                const int pixel_x = left + column;
                const int pixel_y = top + row;
                const uint16_t pixel = (alpha == 255) ? color : blend_rgb565(color, pixel_buffer_get_pixel_rgb565(buffer, pixel_x, pixel_y), alpha);
                pixel_buffer_set_pixel_rgb565(buffer, pixel_x, pixel_y, pixel, conversion);
            }
        }
    }

    memory_free(allocated);
}

/**
 * Calls @a visit with every glyph of @a text and its pen position in 1/16 pixels, applying kerning.
 * @return the total advance in 1/16 pixels
 */
template <typename Visit>
int32_t for_each_glyph(BinFont* font, const char* text, Visit visit) {
    // When the file can't be kept open, every glyph lookup opens it by itself
    const bool session = binfont_begin(font) == ERROR_NONE;
    const char* end = text + strlen(text);
    int32_t pen_x16 = 0;
    uint32_t previous_glyph_id = 0;
    while (text < end) {
        uint32_t codepoint;
        utf8_next(&text, end, &codepoint);
        BinFontGlyph glyph;
        if (!binfont_get_glyph(font, codepoint, &glyph)) {
            previous_glyph_id = 0;
            continue;
        }
        if (previous_glyph_id != 0) {
            pen_x16 += binfont_get_kerning_x16(font, previous_glyph_id, glyph.glyph_id);
        }
        visit(glyph, pen_x16);
        pen_x16 += static_cast<int32_t>(glyph.advance_x16);
        previous_glyph_id = glyph.glyph_id;
    }
    if (session) {
        binfont_end(font);
    }
    return pen_x16;
}

} // namespace

extern "C" {

int binfont_draw_glyph_rgb565(PixelBuffer* buffer, int x, int baseline_y, BinFont* font, uint32_t codepoint, uint16_t color, PixelBufferConversion conversion) {
    BinFontGlyph glyph;
    if (!binfont_get_glyph(font, codepoint, &glyph)) {
        return 0;
    }
    draw_glyph(buffer, x, baseline_y, font, glyph, color, conversion);
    return static_cast<int>((glyph.advance_x16 + 8) >> 4);
}

int binfont_draw_text_rgb565(PixelBuffer* buffer, int x, int baseline_y, BinFont* font, const char* text, uint16_t color, PixelBufferConversion conversion) {
    const int32_t width_x16 = for_each_glyph(font, text, [&](const BinFontGlyph& glyph, int32_t pen_x16) {
        draw_glyph(buffer, x + ((pen_x16 + 8) >> 4), baseline_y, font, glyph, color, conversion);
    });
    return (width_x16 + 8) >> 4;
}

int32_t binfont_measure_text_x16(BinFont* font, const char* text) {
    return for_each_glyph(font, text, [](const BinFontGlyph&, int32_t) {});
}

}
