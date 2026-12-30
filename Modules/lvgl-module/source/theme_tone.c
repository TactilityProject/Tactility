// SPDX-License-Identifier: Apache-2.0
#include <lvgl.h>
#include <lvgl/theme.h>

#include <math.h>
#include <stdbool.h>

// Oklab (https://bottosson.github.io/posts/oklab/): a perceptual colour space, so a chroma looks equally strong for every hue and lightness

typedef struct {
    float l;
    float a;
    float b;
} Oklab;

static float srgb_to_linear(uint8_t value) {
    const float v = (float)value / 255.0f;
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static uint8_t linear_to_srgb(float value) {
    if (value <= 0.0f) {
        return 0;
    }
    if (value >= 1.0f) {
        return 255;
    }
    const float v = value <= 0.0031308f ? value * 12.92f : 1.055f * powf(value, 1.0f / 2.4f) - 0.055f;
    return (uint8_t)lroundf(v * 255.0f);
}

static Oklab color_to_oklab(lv_color_t color) {
    const float r = srgb_to_linear(color.red);
    const float g = srgb_to_linear(color.green);
    const float b = srgb_to_linear(color.blue);
    const float l = cbrtf(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = cbrtf(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = cbrtf(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return (Oklab) {
        .l = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
        .a = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
        .b = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s,
    };
}

/** Converts to linear sRGB, which can be outside of 0 to 1 when the colour is out of gamut */
static void oklab_to_linear(Oklab lab, float rgb[3]) {
    const float l = powf(lab.l + 0.3963377774f * lab.a + 0.2158037573f * lab.b, 3.0f);
    const float m = powf(lab.l - 0.1055613458f * lab.a - 0.0638541728f * lab.b, 3.0f);
    const float s = powf(lab.l - 0.0894841775f * lab.a - 1.2914855480f * lab.b, 3.0f);
    rgb[0] = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    rgb[1] = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    rgb[2] = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
}

static lv_color_t oklab_to_color(Oklab lab) {
    float rgb[3];
    oklab_to_linear(lab, rgb);
    return lv_color_make(linear_to_srgb(rgb[0]), linear_to_srgb(rgb[1]), linear_to_srgb(rgb[2]));
}

static bool is_in_gamut(Oklab lab) {
    float rgb[3];
    oklab_to_linear(lab, rgb);
    for (int i = 0; i < 3; i++) {
        if (rgb[i] < -0.0001f || rgb[i] > 1.0001f) {
            return false;
        }
    }
    return true;
}

/**
 * Tints a grey with the hue of a colour, like the neutral tones of Material 3.
 * @param hue_source the colour that gives the hue
 * @param chroma the strength of the tint, in thousandths of Oklch chroma
 * @param grey the grey that gives the lightness
 */
lv_color_t lvgl_theme_neutral_tone(lv_color_t hue_source, int32_t chroma, lv_color_t grey) {
    const Oklab source = color_to_oklab(hue_source);
    const float source_chroma = hypotf(source.a, source.b);
    Oklab result = color_to_oklab(grey);
    // A grey hue source has no hue to tint with
    if (source_chroma > 0.0001f) {
        const float scale = (float)chroma / 1000.0f / source_chroma;
        result.a = source.a * scale;
        result.b = source.b * scale;
    }
    return oklab_to_color(result);
}

/**
 * The colour with the hue and chroma of a colour at a tone, like the tonal palettes of Material 3.
 * The chroma is reduced when the colour at that tone is out of gamut.
 * @param source the colour that gives the hue and chroma
 * @param tone the lightness from 0 (black) to 100 (white), as the CIE L* of a grey. Strong colours differ up to about 3.5 from it.
 */
lv_color_t lvgl_theme_palette_tone(lv_color_t source, int32_t tone) {
    const float lightness = (float)tone;
    const float luminance = lightness > 8.0f ? powf((lightness + 16.0f) / 116.0f, 3.0f) : lightness / 903.3f;
    const Oklab source_lab = color_to_oklab(source);
    // Oklab lightness of a grey with this luminance
    Oklab result = { .l = cbrtf(luminance), .a = source_lab.a, .b = source_lab.b };
    if (!is_in_gamut(result)) {
        float low = 0.0f;
        float high = 1.0f;
        for (int i = 0; i < 16; i++) {
            const float scale = (low + high) / 2.0f;
            const Oklab candidate = { .l = result.l, .a = source_lab.a * scale, .b = source_lab.b * scale };
            if (is_in_gamut(candidate)) {
                low = scale;
            } else {
                high = scale;
            }
        }
        result.a = source_lab.a * low;
        result.b = source_lab.b * low;
    }
    return oklab_to_color(result);
}

/** lvgl_theme_lerp() for the LVGL Style Sheets */
int32_t lvgl_theme_size_value(int32_t compact, int32_t regular, int32_t size) {
    return lvgl_theme_lerp(compact, regular, (uint8_t)size);
}
