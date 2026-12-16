#include "doctest.h"

#include <lvgl/theme.h>

#include <lvgl.h>

#include <algorithm>
#include <cmath>

// From the private headers of lvgl-module
extern "C" {
lv_theme_t* lvgl_theme_init_for_display(lv_display_t* display, bool isMonoDisplay, bool supportsAnimations);
void lvgl_theme_deinit(void);
extern lv_obj_class_t lvgl_statusbar_class;
}

namespace {

double getLuminance(lv_color_t color) {
    const auto linear = [](uint8_t value) {
        const double v = value / 255.0;
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.red) + 0.7152 * linear(color.green) + 0.0722 * linear(color.blue);
}

/** The contrast ratio of WCAG */
double getContrast(lv_color_t a, lv_color_t b) {
    const double left = getLuminance(a);
    const double right = getLuminance(b);
    return (std::max(left, right) + 0.05) / (std::min(left, right) + 0.05);
}

} // namespace

TEST_CASE("theme: colours contrast with the background in both modes") {
    const bool initialized = lv_is_initialized();
    if (!initialized) {
        lv_init();
    }
    lv_display_t* display = lv_display_create(320, 240);
    REQUIRE(display != nullptr);
    LvglThemeSettings original;
    lvgl_theme_get_settings(&original);

    for (const bool dark : { false, true }) {
        CAPTURE(dark);
        LvglThemeSettings settings;
        lvgl_theme_get_default_settings(&settings);
        settings.is_dark = dark;
        lvgl_theme_set_settings(&settings);
        lv_display_set_theme(display, lvgl_theme_init_for_display(display, false, false));
        lv_obj_t* screen = lv_obj_create(nullptr);

        const auto checkContrast = [screen] {
            const lv_color_t background = lv_obj_get_style_bg_color(screen, LV_PART_MAIN);
            CHECK_GE(getContrast(lv_theme_get_color_primary(screen), background), 4.5);
            CHECK_GE(getContrast(lv_theme_get_color_secondary(screen), background), 4.5);
        };
        checkContrast();
        // The theme is initialized again on every change
        lv_display_set_resolution(display, 240, 800);
        checkContrast();
        lv_display_set_resolution(display, 320, 240);
        checkContrast();

        // The strip at the side of the display is a small step from the background, and its text stays readable
        lv_obj_t* statusbar = lv_obj_class_create_obj(&lvgl_statusbar_class, screen);
        lv_obj_class_init_obj(statusbar);
        lv_obj_add_state(statusbar, LV_STATE_USER_1);
        const lv_color_t strip = lv_obj_get_style_bg_color(statusbar, LV_PART_MAIN);
        const double step = getContrast(strip, lv_obj_get_style_bg_color(lv_obj_create(screen), LV_PART_MAIN));
        CHECK_GE(step, 1.15);
        CHECK_LE(step, 1.35);
        CHECK_GE(getContrast(lv_obj_get_style_text_color(statusbar, LV_PART_MAIN), strip), 7.0);

        lv_obj_delete(screen);
    }

    lvgl_theme_set_settings(&original);
    lv_display_delete(display);
    lvgl_theme_deinit();
    if (!initialized) {
        lv_deinit();
    }
}
