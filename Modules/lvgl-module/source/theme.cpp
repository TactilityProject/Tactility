// SPDX-License-Identifier: Apache-2.0
#include <lvgl/theme.h>
#include <lvgl/theme_private.h>

#include <lvgl/lvgl.h>
#include <lvgl/fonts.h>
#include <lvgl_private.h>
#include <tactility/log.h>

#include "themes/lv_theme_material.h"
#include "themes/lv_theme_material_mono.h"

constexpr auto* TAG = "lvgl_theme";

enum class ActiveTheme {
    None,
    Material,
    MaterialMono
};

static LvglThemeSettings theme_settings;
static bool theme_settings_set = false;
#ifdef CONFIG_TT_UI_SPACING
static uint8_t default_spacing = CONFIG_TT_UI_SPACING;
#else
static uint8_t default_spacing = 100;
#endif
#ifdef CONFIG_TT_UI_SIZE
static uint8_t default_size = CONFIG_TT_UI_SIZE;
#else
static uint8_t default_size = 100;
#endif
#ifdef CONFIG_TT_LAUNCHER_ICON_SIZE_SCALE
static uint16_t launcher_icon_size_scale = CONFIG_TT_LAUNCHER_ICON_SIZE_SCALE;
#else
static uint16_t launcher_icon_size_scale = 100;
#endif
#ifdef CONFIG_TT_LAUNCHER_ICON_SPACING_SCALE
static uint16_t launcher_icon_spacing_scale = CONFIG_TT_LAUNCHER_ICON_SPACING_SCALE;
#else
static uint16_t launcher_icon_spacing_scale = 100;
#endif
static ActiveTheme active_theme = ActiveTheme::None;
// The primary and secondary role of the material theme, which lv_theme_get_color_primary() and lv_theme_get_color_secondary() return
static lv_color_t role_primary;
static lv_color_t role_secondary;

void lvgl_theme_get_default_settings(LvglThemeSettings* settings) {
    lv_theme_material_config_t material_config;
    lv_theme_material_config_init(&material_config);
    settings->is_dark = TT_LVGL_THEME_DARK;
    settings->is_mono = false;
    settings->animations_enabled = true;
    settings->color_primary = material_config.color_primary;
    settings->color_secondary = material_config.color_secondary;
    settings->color_error = material_config.color_error;
    settings->spacing = default_spacing;
    settings->size = default_size;
    settings->surface_tint = material_config.surface_tint;
}

void lvgl_theme_set_default_density(uint8_t spacing, uint8_t size) {
    default_spacing = spacing;
    default_size = size;
}

static uint16_t default_font_size = 0;

void lvgl_theme_set_default_font_size(uint16_t size) {
    default_font_size = size;
}

uint16_t lvgl_theme_get_default_font_size(void) {
    return default_font_size;
}

void lvgl_theme_set_launcher_scales(uint16_t icon_size_percent, uint16_t icon_spacing_percent) {
    launcher_icon_size_scale = icon_size_percent;
    launcher_icon_spacing_scale = icon_spacing_percent;
}

uint16_t lvgl_theme_get_launcher_icon_size_scale(void) {
    return launcher_icon_size_scale;
}

uint16_t lvgl_theme_get_launcher_icon_spacing_scale(void) {
    return launcher_icon_spacing_scale;
}

void lvgl_theme_get_settings(LvglThemeSettings* settings) {
    if (theme_settings_set) {
        *settings = theme_settings;
    } else {
        lvgl_theme_get_default_settings(settings);
    }
}

void lvgl_theme_set_settings(const LvglThemeSettings* settings) {
    theme_settings = *settings;
    theme_settings_set = true;
}

bool lvgl_theme_is_mono() {
    return active_theme == ActiveTheme::MaterialMono;
}

uint8_t lvgl_theme_get_spacing() {
    LvglThemeSettings settings;
    lvgl_theme_get_settings(&settings);
    return settings.spacing;
}

uint8_t lvgl_theme_get_size() {
    LvglThemeSettings settings;
    lvgl_theme_get_settings(&settings);
    return settings.size;
}

static lv_theme_t* get_active_theme() {
    switch (active_theme) {
        case ActiveTheme::Material:
            return lv_theme_material_get();
        case ActiveTheme::MaterialMono:
            return lv_theme_material_mono_get();
        default:
            return nullptr;
    }
}

void lvgl_theme_deinit() {
    switch (active_theme) {
        case ActiveTheme::Material:
            lv_theme_material_deinit();
            break;
        case ActiveTheme::MaterialMono:
            lv_theme_material_mono_deinit();
            break;
        default:
            break;
    }
    active_theme = ActiveTheme::None;
}

static void apply_role_colors() {
    lv_theme_t* theme = lv_theme_material_get();
    if (theme != nullptr) {
        theme->color_primary = role_primary;
        theme->color_secondary = role_secondary;
    }
}

static void on_resolution_changed(lv_event_t* event);

// The theme initializes itself again when the resolution changes, which resets its colours to the seed colours.
// It also moves its own callback to the end of the list, so this one has to follow it every time.
static void follow_resolution_changes(lv_display_t* display) {
    lv_display_remove_event_cb_with_user_data(display, on_resolution_changed, nullptr);
    lv_display_add_event_cb(display, on_resolution_changed, LV_EVENT_RESOLUTION_CHANGED, nullptr);
}

static void on_resolution_changed(lv_event_t* event) {
    apply_role_colors();
    follow_resolution_changes(static_cast<lv_display_t*>(lv_event_get_target(event)));
}

lv_theme_t* lvgl_theme_init_for_display(lv_display_t* display, bool isMonoDisplay, bool supportsAnimations) {
    LvglThemeSettings settings;
    lvgl_theme_get_settings(&settings);
    const bool animations_enabled = settings.animations_enabled && supportsAnimations;
    const ActiveTheme required_theme = (isMonoDisplay || settings.is_mono) ? ActiveTheme::MaterialMono : ActiveTheme::Material;

    // Only one theme is allocated at a time, and the widgets of other displays use its styles
    if (active_theme != ActiveTheme::None && active_theme != required_theme) {
        lv_theme_t* used_theme = get_active_theme();
        for (lv_display_t* other = lv_display_get_next(nullptr); other != nullptr; other = lv_display_get_next(other)) {
            if (other != display && lv_display_get_theme(other) == used_theme) {
                LOG_W(TAG, "Displays need different themes: using the theme of the first display");
                return used_theme;
            }
        }
        lvgl_theme_deinit();
    }

    lv_theme_t* theme;
    if (required_theme == ActiveTheme::MaterialMono) {
        lv_theme_material_mono_config_t config;
        lv_theme_material_mono_config_init(&config);
        config.is_dark = settings.is_dark;
        config.spacing = settings.spacing;
        config.size = settings.size;
        config.animations_enabled = animations_enabled;
        config.font_small = lvgl_get_text_font(FONT_SIZE_SMALL);
        config.font_normal = lvgl_get_text_font(FONT_SIZE_DEFAULT);
        config.font_large = lvgl_get_text_font(FONT_SIZE_LARGE);
        theme = lv_theme_material_mono_init(display, &config);
    } else {
        lv_theme_material_config_t config;
        lv_theme_material_config_init(&config);
        config.is_dark = settings.is_dark;
        config.spacing = settings.spacing;
        config.size = settings.size;
        config.animations_enabled = animations_enabled;
        config.color_primary = settings.color_primary;
        config.color_secondary = settings.color_secondary;
        config.color_error = settings.color_error;
        config.surface_tint = settings.surface_tint;
        config.font_small = lvgl_get_text_font(FONT_SIZE_SMALL);
        config.font_normal = lvgl_get_text_font(FONT_SIZE_DEFAULT);
        config.font_large = lvgl_get_text_font(FONT_SIZE_LARGE);
        theme = lv_theme_material_init(display, &config);
        // The tones of @color-primary and @color-secondary in material.lss
        const int32_t tone = settings.is_dark ? 80 : 40;
        role_primary = lvgl_theme_palette_tone(settings.color_primary, tone);
        role_secondary = lvgl_theme_palette_tone(settings.color_secondary, tone);
        apply_role_colors();
        follow_resolution_changes(display);
    }
    active_theme = required_theme;

    return theme;
}
