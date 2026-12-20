// SPDX-License-Identifier: Apache-2.0
#define LV_USE_PRIVATE_API 1 // For lv_text_get_width()

#include <lvgl_window_manager/dialog.h>
#include "window_manager_internal.h"

#include <localisation/tr.h>
#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/tabs.h>

#include <tactility/Memory.hpp>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace {

constexpr uint32_t PALETTE_COLUMNS = 10;
constexpr uint32_t PALETTE_TAB = 0;
constexpr uint32_t CUSTOM_TAB = 1;
/** The amount that the - and + buttons change the value of a slider by */
constexpr int32_t SLIDER_STEP = 5;
/** The hue bar has a segment from each primary or secondary colour to the next, as a gradient has only two colours */
constexpr uint32_t HUE_SEGMENTS = 6;
/** "#RRGGBB" */
constexpr uint32_t HEX_TEXT_LENGTH = 7;

uint32_t toRgb(lv_color_t color) {
    return lv_color_to_u32(color) & 0xFFFFFF;
}

/** @return true when the text is 6 hex digits, optionally after a '#' */
bool parseHex(const char* text, uint32_t* color) {
    if (text[0] == '#') {
        text++;
    }
    if (strlen(text) != 6) {
        return false;
    }
    uint32_t value = 0;
    for (size_t i = 0; i < 6; i++) {
        const char c = text[i];
        uint32_t digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    *color = value;
    return true;
}

/** Black or white, whichever can be read on the colour */
lv_color_t contrastColor(uint32_t color) {
    const uint32_t r = (color >> 16) & 0xFF;
    const uint32_t g = (color >> 8) & 0xFF;
    const uint32_t b = color & 0xFF;
    return (r * 299 + g * 587 + b * 114) / 1000 > 150 ? lv_color_black() : lv_color_white();
}

/** The widgets are only used with the LVGL lock held */
class ColorDialog final : public DialogContent {

    std::string title;
    uint32_t color;
    bool showDefaultButton;
    WindowColorDialogResultFn onResult;
    void* userData;

    void* handle = nullptr;
    lv_group_t* group = nullptr;
    WindowColorDialogResult result = WINDOW_COLOR_DIALOG_DISMISSED;
    /** Set while the widgets are updated from the colour, so their change events don't update the colour again */
    bool updating = false;

    lv_obj_t* closeContainer = nullptr;
    lv_obj_t* tabs = nullptr;
    lv_obj_t* body = nullptr;
    lv_obj_t* palettePanel = nullptr;
    lv_obj_t* paletteGrid = nullptr;
    lv_obj_t* customPanel = nullptr;
    lv_obj_t* preview = nullptr;
    lv_obj_t* hexTextarea = nullptr;
    lv_obj_t* hueSlider = nullptr;
    lv_obj_t* saturationSlider = nullptr;
    lv_obj_t* brightnessSlider = nullptr;
    lv_obj_t* hueValue = nullptr;
    lv_obj_t* saturationValue = nullptr;
    lv_obj_t* brightnessValue = nullptr;
    /** The bars behind the sliders show the colours that their values give, with the other values as they are */
    lv_obj_t* hueBar = nullptr;
    lv_obj_t* saturationBar = nullptr;
    lv_obj_t* brightnessBar = nullptr;
    lv_obj_t* footer = nullptr;
    lv_obj_t* okButton = nullptr;

    static ColorDialog* self(lv_event_t* event) {
        return static_cast<ColorDialog*>(lv_event_get_user_data(event));
    }

    static void onClosePressed(lv_event_t* event) {
        dialog_content_close_locked(self(event)->handle, false);
    }

    static void onOkPressed(lv_event_t* event) {
        auto* dialog = self(event);
        dialog->result = WINDOW_COLOR_DIALOG_PICKED;
        dialog_content_close_locked(dialog->handle, true);
    }

    static void onDefaultPressed(lv_event_t* event) {
        auto* dialog = self(event);
        dialog->result = WINDOW_COLOR_DIALOG_DEFAULT;
        dialog_content_close_locked(dialog->handle, true);
    }

    static void onSwatchPressed(lv_event_t* event) {
        auto* dialog = self(event);
        auto* swatch = static_cast<lv_obj_t*>(lv_event_get_current_target(event));
        dialog->color = swatchColor(lv_obj_get_index(swatch));
        dialog->showColor(nullptr);
        // OK is the likely next step
        lv_group_focus_obj(dialog->footer);
        lvgl_grid_navigation_focus_without_touch(dialog->footer, dialog->okButton);
    }

    static void onTabChanged(lv_event_t* event) {
        self(event)->showTab(lvgl_tabs_get_selected(self(event)->tabs));
    }

    static void onSliderChanged(lv_event_t* event) {
        auto* dialog = self(event);
        if (dialog->updating) {
            return;
        }
        const auto hue = static_cast<uint16_t>(lv_slider_get_value(dialog->hueSlider));
        const auto saturation = static_cast<uint8_t>(lv_slider_get_value(dialog->saturationSlider));
        const auto brightness = static_cast<uint8_t>(lv_slider_get_value(dialog->brightnessSlider));
        dialog->color = toRgb(lv_color_hsv_to_rgb(hue, saturation, brightness));
        dialog->showColor(static_cast<lv_obj_t*>(lv_event_get_current_target(event)));
    }

    static void onHexChanged(lv_event_t* event) {
        auto* dialog = self(event);
        uint32_t parsed = 0;
        if (dialog->updating || !parseHex(lv_textarea_get_text(dialog->hexTextarea), &parsed)) {
            return;
        }
        dialog->color = parsed;
        dialog->showColor(dialog->hexTextarea);
    }

    /** Enter in the text field shows the colour of its text, or the text of the colour when it isn't valid */
    static void onHexReady(lv_event_t* event) {
        self(event)->showColor(nullptr);
    }

    /**
     * Shows the colour in every widget except the one that set it, so that e.g. a slider keeps its own value
     * @param[in] source the widget that changed the colour, or NULL
     */
    void showColor(lv_obj_t* source) {
        updating = true;
        lv_obj_set_style_bg_color(preview, lv_color_hex(color), LV_STATE_DEFAULT);
        if (source != hexTextarea) {
            char text[HEX_TEXT_LENGTH + 1];
            snprintf(text, sizeof(text), "#%06" PRIX32, color);
            lv_textarea_set_text(hexTextarea, text);
        }
        if (source != hueSlider && source != saturationSlider && source != brightnessSlider) {
            const lv_color_hsv_t hsv = lv_color_rgb_to_hsv((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
            lv_slider_set_value(hueSlider, hsv.h, LV_ANIM_OFF);
            lv_slider_set_value(saturationSlider, hsv.s, LV_ANIM_OFF);
            lv_slider_set_value(brightnessSlider, hsv.v, LV_ANIM_OFF);
        }
        lv_label_set_text_fmt(hueValue, "%" LV_PRId32 "°", lv_slider_get_value(hueSlider));
        lv_label_set_text_fmt(saturationValue, "%" LV_PRId32 "%%", lv_slider_get_value(saturationSlider));
        lv_label_set_text_fmt(brightnessValue, "%" LV_PRId32 "%%", lv_slider_get_value(brightnessSlider));
        updateBars();
        const uint32_t count = lv_obj_get_child_count(paletteGrid);
        for (uint32_t i = 0; i < count; i++) {
            auto* swatch = lv_obj_get_child(paletteGrid, static_cast<int32_t>(i));
            const bool selected = swatchColor(static_cast<int32_t>(i)) == color;
            lv_obj_set_hidden(lv_obj_get_child(swatch, 0), !selected);
        }
        updating = false;
    }

    static void setGradient(lv_obj_t* obj, lv_color_t from, lv_color_t to) {
        lv_obj_set_style_bg_color(obj, from, LV_STATE_DEFAULT);
        lv_obj_set_style_bg_grad_color(obj, to, LV_STATE_DEFAULT);
    }

    void updateBars() {
        const auto hue = static_cast<uint16_t>(lv_slider_get_value(hueSlider));
        const auto saturation = static_cast<uint8_t>(lv_slider_get_value(saturationSlider));
        const auto brightness = static_cast<uint8_t>(lv_slider_get_value(brightnessSlider));
        constexpr uint16_t SEGMENT_HUE = 360 / HUE_SEGMENTS;
        for (uint32_t i = 0; i < HUE_SEGMENTS; i++) {
            setGradient(lv_obj_get_child(hueBar, static_cast<int32_t>(i)),
                lv_color_hsv_to_rgb(i * SEGMENT_HUE, saturation, brightness),
                lv_color_hsv_to_rgb(((i + 1) * SEGMENT_HUE) % 360, saturation, brightness));
        }
        setGradient(saturationBar, lv_color_hsv_to_rgb(hue, 0, brightness), lv_color_hsv_to_rgb(hue, 100, brightness));
        setGradient(brightnessBar, lv_color_hsv_to_rgb(hue, saturation, 0), lv_color_hsv_to_rgb(hue, saturation, 100));
    }

    /** The grid navigation row of a slider: the slider is in its track, which is in the row */
    static lv_obj_t* sliderRow(lv_obj_t* slider) {
        return lv_obj_get_parent(lv_obj_get_parent(slider));
    }

    /** Only the shown tab is in the focus group, after the header and before the footer */
    void showTab(uint32_t tab) {
        const bool palette = tab == PALETTE_TAB;
        lv_obj_set_hidden(palettePanel, !palette);
        lv_obj_set_hidden(customPanel, palette);
        lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
        lv_group_remove_all_objs(group);
        lv_group_add_obj(group, closeContainer);
        lv_group_add_obj(group, tabs);
        if (palette) {
            lv_group_add_obj(group, paletteGrid);
        } else {
            lv_group_add_obj(group, hexTextarea);
            lv_group_add_obj(group, sliderRow(hueSlider));
            lv_group_add_obj(group, sliderRow(saturationSlider));
            lv_group_add_obj(group, sliderRow(brightnessSlider));
        }
        lv_group_add_obj(group, footer);
        lv_group_focus_obj(tabs);
    }

    lv_obj_t* createRow(lv_obj_t* parent, lv_flex_flow_t flow) {
        auto* row = lv_obj_create(parent);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, flow);
        return row;
    }

    void createHeader(lv_obj_t* card) {
        auto* header = createRow(card, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(header, LV_DPX(4), LV_STATE_DEFAULT);
        lv_obj_set_style_pad_column(header, LV_DPX(4), LV_STATE_DEFAULT);

        // A plain button ignores left and right, so it's a grid navigation group of its own to reach the tabs with the keys
        closeContainer = lv_obj_create(header);
        lv_obj_remove_style_all(closeContainer);
        lv_obj_set_size(closeContainer, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        auto* close_button = lvgl_icon_button_create(closeContainer);
        lv_obj_add_event_cb(close_button, onClosePressed, LV_EVENT_SHORT_CLICKED, this);
        auto* close_label = lv_label_create(close_button);
        lv_label_set_text(close_label, LVGL_ICON_SHARED_CLOSE);
        lv_obj_set_style_text_font(close_label, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
        lvgl_grid_navigation_add(closeContainer);
        lvgl_grid_navigation_focus_without_touch(closeContainer, close_button);

        auto* title_label = lv_label_create(header);
        lv_label_set_text(title_label, title.c_str());
        lv_label_set_long_mode(title_label, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_flex_grow(title_label, 1);

        tabs = lvgl_tabs_create(header);
        lvgl_tabs_set_mode(tabs, LVGL_TABS_MODE_WRAP);
        lvgl_tabs_add_tab(tabs, tr("Palette"));
        lvgl_tabs_add_tab(tabs, tr("Custom"));
        lv_obj_add_event_cb(tabs, onTabChanged, LV_EVENT_VALUE_CHANGED, this);
    }

    /** The swatches are in the order of the palette. Their background is not read, as the theme changes it while pressed. */
    static uint32_t swatchColor(int32_t index) {
        return toRgb(lv_palette_main(static_cast<lv_palette_t>(index)));
    }

    void createPalette(int32_t swatchSize, int32_t gap) {
        palettePanel = createRow(body, LV_FLEX_FLOW_COLUMN);
        paletteGrid = createRow(palettePanel, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_gap(paletteGrid, gap, LV_STATE_DEFAULT);
        for (int palette = 0; palette < LV_PALETTE_LAST; palette++) {
            auto* swatch = lv_button_create(paletteGrid);
            lv_obj_set_size(swatch, swatchSize, swatchSize);
            lv_obj_set_style_pad_all(swatch, 0, LV_STATE_DEFAULT);
            lv_obj_set_style_radius(swatch, LV_RADIUS_CIRCLE, LV_STATE_DEFAULT);
            lv_obj_set_style_shadow_width(swatch, 0, LV_STATE_DEFAULT);
            lv_obj_set_style_border_width(swatch, 0, LV_STATE_DEFAULT);
            const lv_color_t swatch_color = lv_palette_main(static_cast<lv_palette_t>(palette));
            lv_obj_set_style_bg_color(swatch, swatch_color, LV_STATE_DEFAULT);
            lv_obj_set_style_bg_color(swatch, swatch_color, LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(swatch, LV_OPA_COVER, LV_STATE_DEFAULT);
            lv_obj_add_event_cb(swatch, onSwatchPressed, LV_EVENT_SHORT_CLICKED, this);
            // Marks the selected colour. Hidden for the others.
            auto* check = lv_label_create(swatch);
            lv_label_set_text(check, LV_SYMBOL_OK);
            lv_obj_set_style_text_color(check, contrastColor(toRgb(swatch_color)), LV_STATE_DEFAULT);
            lv_obj_center(check);
        }
        lvgl_grid_navigation_add(paletteGrid);
    }

    static lv_obj_t* createBar(lv_obj_t* parent) {
        auto* bar = lv_obj_create(parent);
        lv_obj_remove_style_all(bar);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_STATE_DEFAULT);
        lv_obj_set_style_bg_grad_dir(bar, LV_GRAD_DIR_HOR, LV_STATE_DEFAULT);
        lv_obj_set_clickable(bar, false);
        return bar;
    }

    /** Margin around the knob that still takes touch */
    static int32_t knobTouchPad() {
        return LV_DPX(8);
    }

    /** Touch takes the area of the round knob of the theme, wider than the line that is drawn */
    static void onSliderHitTest(lv_event_t* event) {
        auto* slider = lv_event_get_current_target_obj(event);
        auto* info = static_cast<lv_hit_test_info_t*>(lv_event_get_param(event));
        const lv_area_t& knob = reinterpret_cast<lv_slider_t*>(slider)->right_knob_area;
        const int32_t center = (knob.x1 + knob.x2) / 2;
        const int32_t half_width = lv_obj_get_height(slider) / 2 + lv_obj_get_style_pad_top(slider, LV_PART_KNOB) + knobTouchPad();
        lv_area_t area = { center - half_width, knob.y1 - knobTouchPad(), center + half_width, knob.y2 + knobTouchPad() };
        info->res = lv_area_is_point_on(&area, info->point, 0);
    }

    static void stepSlider(lv_event_t* event, int32_t direction) {
        auto* slider = static_cast<lv_obj_t*>(lv_event_get_user_data(event));
        const int32_t value = lv_slider_get_value(slider) + direction * SLIDER_STEP;
        lv_slider_set_value(slider, LV_CLAMP(lv_slider_get_min_value(slider), value, lv_slider_get_max_value(slider)), LV_ANIM_OFF);
        lv_obj_send_event(slider, LV_EVENT_VALUE_CHANGED, nullptr);
    }

    static void onMinusPressed(lv_event_t* event) {
        stepSlider(event, -1);
    }

    static void onPlusPressed(lv_event_t* event) {
        stepSlider(event, 1);
    }

    /** As small as its symbol: it's for the keys, the slider is for touch */
    static lv_obj_t* createStepButton(lv_obj_t* parent, const char* symbol) {
        auto* button = lv_button_create(parent);
        const int32_t size = static_cast<int32_t>(lvgl_get_text_font_height(FONT_SIZE_SMALL)) + LV_DPX(4);
        lv_obj_set_size(button, size, size);
        lv_obj_set_style_pad_all(button, 0, LV_STATE_DEFAULT);
        auto* label = lv_label_create(button);
        lv_label_set_text(label, symbol);
        lv_obj_set_style_text_font(label, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
        lv_obj_center(label);
        return button;
    }

    static lv_obj_t* createLabel(lv_obj_t* parent, const char* text, int32_t width, lv_text_align_t align) {
        auto* label = lv_label_create(parent);
        lv_label_set_text(label, text);
        lv_obj_set_style_text_font(label, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
        lv_obj_set_style_text_align(label, align, LV_STATE_DEFAULT);
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_CLIP);
        lv_obj_set_width(label, width);
        return label;
    }

    /**
     * Creates "[name] [-] [track] [+] [value]", where the track is the bar with a slider over it that only draws its knob.
     * The row is a grid navigation group: left and right move between the buttons and the slider.
     * @param[out] bar the bar behind the slider
     * @param[out] value the label with the value
     * @return the slider
     */
    lv_obj_t* createSlider(lv_obj_t* parent, const char* name, int32_t max, int32_t nameWidth, int32_t valueWidth, int32_t gap, lv_obj_t** bar, lv_obj_t** value) {
        auto* row = createRow(parent, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, gap, LV_STATE_DEFAULT);
        createLabel(row, name, nameWidth, LV_TEXT_ALIGN_LEFT);
        auto* minus = createStepButton(row, LV_SYMBOL_MINUS);

        auto* track = lv_obj_create(row);
        lv_obj_remove_style_all(track);
        lv_obj_set_height(track, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(track, 1);
        lv_obj_set_scrollable(track, false);
        // Grid navigation skips it, so the keys use the buttons. Its slider takes touch.
        lv_obj_set_clickable(track, false);
        // The knob is larger than the track
        lv_obj_set_overflow_visible(track, true);
        lv_obj_set_overflow_visible(row, true);
        *bar = createBar(track);
        lv_obj_set_floating(*bar, true);
        lv_obj_set_size(*bar, LV_PCT(100), LV_PCT(100));
        lv_obj_set_height(*bar, LV_PCT(50));
        lv_obj_center(*bar);

        auto* slider = lv_slider_create(track);
        lv_obj_set_width(slider, LV_PCT(100));
        lv_slider_set_range(slider, 0, max);
        lv_obj_set_style_bg_opa(slider, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(slider, LV_OPA_TRANSP, LV_PART_INDICATOR);
        // The knob is a white line as high as the round knob of the theme
        const int32_t line_width = std::max<int32_t>(2, LV_DPX(3));
        const int32_t line_pad = (line_width - lv_obj_get_style_height(slider, LV_PART_MAIN)) / 2;
        lv_obj_set_style_pad_left(slider, line_pad, LV_PART_KNOB);
        lv_obj_set_style_pad_right(slider, line_pad, LV_PART_KNOB);
        lv_obj_set_style_bg_color(slider, lv_color_white(), LV_PART_KNOB);
        lv_obj_set_ext_click_area(slider, lv_obj_get_style_height(slider, LV_PART_MAIN) / 2 + lv_obj_get_style_pad_top(slider, LV_PART_KNOB) + knobTouchPad());
        lv_obj_add_event_cb(slider, onSliderHitTest, LV_EVENT_HIT_TEST, nullptr);
        lv_obj_add_event_cb(slider, onSliderChanged, LV_EVENT_VALUE_CHANGED, this);

        lv_obj_add_event_cb(minus, onMinusPressed, LV_EVENT_SHORT_CLICKED, slider);
        auto* plus = createStepButton(row, LV_SYMBOL_PLUS);
        lv_obj_add_event_cb(plus, onPlusPressed, LV_EVENT_SHORT_CLICKED, slider);
        *value = createLabel(row, "", valueWidth, LV_TEXT_ALIGN_RIGHT);
        lvgl_grid_navigation_add(row);
        return slider;
    }

    static int32_t getTextWidth(const char* text) {
        lv_text_attributes_t attributes;
        lv_text_attributes_init(&attributes);
        return lv_text_get_width(text, strlen(text), lvgl_get_text_font(FONT_SIZE_SMALL), &attributes);
    }

    void createCustom(int32_t gap) {
        customPanel = createRow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(customPanel, gap * 2, LV_STATE_DEFAULT);

        // The names and the values have the width of the widest, so the tracks line up
        const char* hue_name = tr("Hue");
        const char* saturation_name = tr("Saturation");
        const char* brightness_name = tr("Brightness");
        const int32_t name_width = std::max({ getTextWidth("RGB"), getTextWidth(hue_name), getTextWidth(saturation_name), getTextWidth(brightness_name) }) + 1;
        const int32_t value_width = std::max(getTextWidth("359°"), getTextWidth("100%")) + 1;

        auto* hex_row = createRow(customPanel, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(hex_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(hex_row, gap * 2, LV_STATE_DEFAULT);
        createLabel(hex_row, "RGB", name_width, LV_TEXT_ALIGN_LEFT);
        hexTextarea = lv_textarea_create(hex_row);
        // Creating a textarea can add it to the shared keyboard group of the apps. showTab() adds it to the dialog's group.
        lv_group_remove_obj(hexTextarea);
        lv_obj_set_flex_grow(hexTextarea, 1);
        lv_textarea_set_one_line(hexTextarea, true);
        lv_textarea_set_max_length(hexTextarea, HEX_TEXT_LENGTH);
        lv_textarea_set_accepted_chars(hexTextarea, "#0123456789abcdefABCDEF");
        lv_textarea_set_placeholder_text(hexTextarea, "#RRGGBB");
        lv_obj_add_event_cb(hexTextarea, onHexChanged, LV_EVENT_VALUE_CHANGED, this);
        lv_obj_add_event_cb(hexTextarea, onHexReady, LV_EVENT_READY, this);

        hueSlider = createSlider(customPanel, hue_name, 359, name_width, value_width, gap, &hueBar, &hueValue);
        // The segments of the hue bar together make the bar
        lv_obj_set_flex_flow(hueBar, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_bg_opa(hueBar, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        for (uint32_t i = 0; i < HUE_SEGMENTS; i++) {
            auto* segment = createBar(hueBar);
            lv_obj_set_height(segment, LV_PCT(100));
            lv_obj_set_flex_grow(segment, 1);
        }
        saturationSlider = createSlider(customPanel, saturation_name, 100, name_width, value_width, gap, &saturationBar, &saturationValue);
        brightnessSlider = createSlider(customPanel, brightness_name, 100, name_width, value_width, gap, &brightnessBar, &brightnessValue);
    }

    void createFooter(lv_obj_t* card, int32_t swatchSize, int32_t gap) {
        footer = createRow(card, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(footer, gap, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_column(footer, gap, LV_STATE_DEFAULT);
        // In the footer, so it stays visible while the body scrolls. Not clickable, so grid navigation skips it.
        preview = lv_obj_create(footer);
        lv_obj_remove_style_all(preview);
        lv_obj_set_size(preview, swatchSize, swatchSize);
        lv_obj_set_style_radius(preview, LV_RADIUS_CIRCLE, LV_STATE_DEFAULT);
        lv_obj_set_style_bg_opa(preview, LV_OPA_COVER, LV_STATE_DEFAULT);
        lv_obj_set_clickable(preview, false);
        auto* spacer = lv_obj_create(footer);
        lv_obj_remove_style_all(spacer);
        lv_obj_set_size(spacer, 0, 1);
        lv_obj_set_flex_grow(spacer, 1);
        lv_obj_set_clickable(spacer, false);
        if (showDefaultButton) {
            auto* default_button = lv_button_create(footer);
            lv_obj_add_event_cb(default_button, onDefaultPressed, LV_EVENT_SHORT_CLICKED, this);
            lv_label_set_text(lv_label_create(default_button), tr("Default"));
        }
        okButton = lv_button_create(footer);
        lv_obj_add_event_cb(okButton, onOkPressed, LV_EVENT_SHORT_CLICKED, this);
        lv_label_set_text(lv_label_create(okButton), tr("OK"));
        lvgl_grid_navigation_add(footer);
    }

    /** @return the height of the card with only the panel shown */
    int32_t measureHeight(lv_obj_t* card, lv_obj_t* panel) {
        lv_obj_set_hidden(palettePanel, panel != palettePanel);
        lv_obj_set_hidden(customPanel, panel != customPanel);
        lv_obj_update_layout(card);
        return lv_obj_get_height(card);
    }

    /**
     * The card is as wide as a row of the palette and as high as the highest tab, so it keeps its size when the tab changes.
     * When the room is smaller, the palette wraps and the body scrolls.
     */
    void fitCard(lv_obj_t* card, int32_t preferredWidth) {
        lv_obj_t* parent = lv_obj_get_parent(card);
        lv_obj_update_layout(parent);
        const int32_t room_width = lv_obj_get_content_width(parent);
        const int32_t room_height = lv_obj_get_content_height(parent);
        const bool fills = preferredWidth >= room_width;
        lv_obj_set_width(card, std::min(preferredWidth, room_width));
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        const int32_t palette_height = measureHeight(card, palettePanel);
        const int32_t custom_height = measureHeight(card, customPanel);
        const int32_t height = std::max(palette_height, custom_height);
        lv_obj_set_height(card, std::min(height, room_height));
        lv_obj_set_flex_grow(body, 1);
        if (!fills) {
            // A card with room around it keeps the rounded corners that small displays take from it
            lv_obj_remove_local_style_prop(card, LV_STYLE_RADIUS, LV_PART_MAIN);
        }
    }

public:

    ColorDialog(const WindowColorDialogOptions& options, WindowColorDialogResultFn onResult, void* userData) :
        title(options.title), color(options.color & 0xFFFFFF), showDefaultButton(options.show_default_button), onResult(onResult), userData(userData) {}

    void build(void* dialogHandle, lv_obj_t* card, lv_group_t* dialogGroup) override {
        handle = dialogHandle;
        group = dialogGroup;

        const int32_t swatch_size = static_cast<int32_t>(lvgl_get_text_font_height(FONT_SIZE_DEFAULT)) + LV_DPX(12);
        const int32_t gap = LV_DPX(6);

        createHeader(card);

        body = lv_obj_create(card);
        lv_obj_remove_style_all(body);
        lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_hor(body, gap * 2, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_ver(body, gap, LV_STATE_DEFAULT);
        lv_obj_set_scroll_dir(body, LV_DIR_VER);

        createPalette(swatch_size, gap);
        createCustom(gap);
        createFooter(card, swatch_size, gap);

        const int32_t preferred_width = static_cast<int32_t>(PALETTE_COLUMNS) * (swatch_size + gap) - gap + gap * 4;
        fitCard(card, preferred_width);

        // The custom tab opens for a colour that the palette doesn't have
        bool in_palette = false;
        for (int palette = 0; palette < LV_PALETTE_LAST; palette++) {
            in_palette |= toRgb(lv_palette_main(static_cast<lv_palette_t>(palette))) == color;
        }
        const uint32_t tab = in_palette ? PALETTE_TAB : CUSTOM_TAB;
        lvgl_tabs_set_selected(tabs, tab);
        showColor(nullptr);
        // The widgets of the other tab aren't in the focus group when the dialog adds its key handling
        if (tab == PALETTE_TAB) {
            dialog_content_watch_keys_locked(handle, hexTextarea);
            dialog_content_watch_keys_locked(handle, sliderRow(hueSlider));
            dialog_content_watch_keys_locked(handle, sliderRow(saturationSlider));
            dialog_content_watch_keys_locked(handle, sliderRow(brightnessSlider));
        } else {
            dialog_content_watch_keys_locked(handle, paletteGrid);
        }
        showTab(tab);
        lv_group_focus_obj(closeContainer);
    }

    void detach() override {}

    void work() override {}

    void release() override {}

    void deliver(bool confirmed) override {
        if (onResult != nullptr) {
            onResult(confirmed ? result : WINDOW_COLOR_DIALOG_DISMISSED, color, userData);
        }
    }
};

} // namespace

extern "C" error_t window_manager_color_dialog(AppInstanceId app_instance_id, const WindowColorDialogOptions* options, WindowColorDialogResultFn on_result, void* user_data) {
    if (app_instance_id == 0 || options == nullptr || options->title == nullptr) {
        return ERROR_INVALID_ARGUMENT;
    }
    DialogContentPtr content(tt::newObject<ColorDialog>(*options, on_result, user_data));
    if (content == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    return dialog_start_content(app_instance_id, std::move(content));
}
