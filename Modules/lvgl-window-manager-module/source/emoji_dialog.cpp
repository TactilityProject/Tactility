// SPDX-License-Identifier: Apache-2.0
#include <lvgl_window_manager/dialog.h>
#include "window_manager_internal.h"

#include <localisation/tr.h>
#include <lvgl/emoji.h>
#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/toolbar.h>
#include <lvgl/widgets/toolbar_private.h>

#include <tactility/Memory.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace {

/** A UTF-8 encoded codepoint with its terminator */
struct EncodedEmoji {
    char text[5];
};

EncodedEmoji encodeUtf8(uint32_t codepoint) {
    EncodedEmoji result {};
    if (codepoint < 0x80) {
        result.text[0] = static_cast<char>(codepoint);
    } else if (codepoint < 0x800) {
        result.text[0] = static_cast<char>(0xC0 | (codepoint >> 6));
        result.text[1] = static_cast<char>(0x80 | (codepoint & 0x3F));
    } else if (codepoint < 0x10000) {
        result.text[0] = static_cast<char>(0xE0 | (codepoint >> 12));
        result.text[1] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
        result.text[2] = static_cast<char>(0x80 | (codepoint & 0x3F));
    } else {
        result.text[0] = static_cast<char>(0xF0 | (codepoint >> 18));
        result.text[1] = static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
        result.text[2] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
        result.text[3] = static_cast<char>(0x80 | (codepoint & 0x3F));
    }
    return result;
}

/** How much the circle behind an emoji differs from the background */
constexpr lv_opa_t CIRCLE_CONTRAST = LV_OPA_10;

/** The buttons are created in batches, so the dialog shows and responds while they load */
constexpr size_t BATCH_SIZE = 16;
constexpr uint32_t BATCH_PERIOD_MS = 20;

/** The widgets are only used with the LVGL lock held */
class EmojiDialog final : public DialogContent {

    WindowEmojiDialogResultFn onResult;
    void* userData;

    void* handle = nullptr;
    lv_obj_t* grid = nullptr;
    lv_obj_t* search = nullptr;
    /** Fills the room below the search field with a centered label until all emojis are created */
    lv_obj_t* loadingView = nullptr;
    lv_timer_t* loadTimer = nullptr;
    /** The amount of emoji buttons that were created */
    size_t loaded = 0;
    lv_color_t circleColor = {};
    /** The index in lvgl_emoji_codepoints of the picked emoji */
    size_t picked = 0;
    /** The text of the search field in lower case, made when it changes */
    std::string query;

    static void onClosePressed(lv_event_t* event) {
        dialog_content_close_locked(static_cast<EmojiDialog*>(lv_event_get_user_data(event))->handle, false);
    }

    static void onEmojiPressed(lv_event_t* event) {
        auto* self = static_cast<EmojiDialog*>(lv_event_get_user_data(event));
        auto* button = static_cast<lv_obj_t*>(lv_event_get_current_target(event));
        self->picked = lv_obj_get_index(button);
        dialog_content_close_locked(self->handle, true);
    }

    bool matchesQuery(size_t index) const {
        return std::string_view(lvgl_emoji_names[index]).find(query) != std::string_view::npos;
    }

    /** Shows the emojis whose name contains the query */
    static void onQueryChanged(lv_event_t* event) {
        auto* self = static_cast<EmojiDialog*>(lv_event_get_user_data(event));
        self->query = lv_textarea_get_text(self->search);
        std::transform(self->query.begin(), self->query.end(), self->query.begin(), [](unsigned char c) { return std::tolower(c); });
        for (size_t i = 0; i < self->loaded; i++) {
            lv_obj_set_hidden(lv_obj_get_child(self->grid, static_cast<int32_t>(i)), !self->matchesQuery(i));
        }
        lv_obj_scroll_to_y(self->grid, 0, LV_ANIM_OFF);
    }

    void createButton(size_t index) {
        const lv_font_t* font = lvgl_get_text_font(FONT_SIZE_LARGE);
        const int32_t circle_size = lv_font_get_line_height(font) + LV_DPX(12);

        lv_obj_t* button = lv_button_create(grid);
        lv_obj_set_size(button, circle_size, circle_size);
        lv_obj_set_style_pad_all(button, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, LV_STATE_DEFAULT);
        // The monochrome theme keeps its own button style: its displays can't show the shades
        if (!lvgl_theme_is_mono()) {
            lv_obj_set_style_bg_color(button, circleColor, LV_STATE_DEFAULT);
            lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_STATE_DEFAULT);
            lv_obj_set_style_text_color(button, lv_color_white(), LV_STATE_DEFAULT);
            lv_obj_set_style_shadow_width(button, 0, LV_STATE_DEFAULT);
            lv_obj_set_style_border_width(button, 0, LV_STATE_DEFAULT);
        }
        lv_obj_add_event_cb(button, onEmojiPressed, LV_EVENT_CLICKED, this);
        lv_obj_t* label = lv_label_create(button);
        lv_obj_set_style_text_font(label, font, LV_STATE_DEFAULT);
        lv_obj_center(label);
        lv_label_set_text(label, encodeUtf8(lvgl_emoji_codepoints[index]).text);
        lv_obj_set_hidden(button, !matchesQuery(index));
    }

    static void onLoadTimer(lv_timer_t* timer) {
        auto* self = static_cast<EmojiDialog*>(lv_timer_get_user_data(timer));
        const size_t end = std::min(self->loaded + BATCH_SIZE, lvgl_emoji_codepoint_count);
        for (; self->loaded < end; self->loaded++) {
            self->createButton(self->loaded);
        }
        if (self->loaded == lvgl_emoji_codepoint_count) {
            self->stopLoading();
            lv_obj_delete(self->loadingView);
            lv_obj_set_hidden(self->grid, false);
        }
    }

    void stopLoading() {
        if (loadTimer != nullptr) {
            lv_timer_delete(loadTimer);
            loadTimer = nullptr;
        }
    }

public:

    EmojiDialog(WindowEmojiDialogResultFn onResult, void* userData) : onResult(onResult), userData(userData) {}

    void build(void* dialogHandle, lv_obj_t* card, lv_group_t* group) override {
        handle = dialogHandle;

        lv_obj_t* toolbar = lvgl_toolbar_create_base(card, tr("Emoji"));
        // The card doesn't clip its corners, as that takes much LVGL stack. A transparent toolbar keeps them round.
        lv_obj_set_style_bg_opa(toolbar, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onClosePressed, this);

        lv_obj_t* search_row = lv_obj_create(card);
        lv_obj_remove_style_all(search_row);
        lv_obj_set_size(search_row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_hor(search_row, LV_DPX(8), LV_STATE_DEFAULT);
        lv_obj_set_style_pad_ver(search_row, LV_DPX(4), LV_STATE_DEFAULT);

        search = lv_textarea_create(search_row);
        // Creating a textarea can add it to the shared keyboard group of the apps, which isn't the active group now
        lv_group_remove_obj(search);
        lv_group_add_obj(group, search);
        lv_obj_set_width(search, LV_PCT(100));
        lv_textarea_set_one_line(search, true);
        lv_textarea_set_placeholder_text(search, tr("Search"));
        lv_obj_add_event_cb(search, onQueryChanged, LV_EVENT_VALUE_CHANGED, this);

        // Takes the place of the grid until all emojis are created
        loadingView = lv_obj_create(card);
        lv_obj_remove_style_all(loadingView);
        lv_obj_set_width(loadingView, LV_PCT(100));
        lv_obj_set_flex_grow(loadingView, 1);
        lv_obj_t* loading_label = lv_label_create(loadingView);
        lv_label_set_text(loading_label, tr("Loading..."));
        lv_obj_center(loading_label);

        grid = lv_obj_create(card);
        lv_obj_set_hidden(grid, true);
        lv_obj_set_width(grid, LV_PCT(100));
        lv_obj_set_flex_grow(grid, 1);
        lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_all(grid, LV_DPX(4), LV_STATE_DEFAULT);
        lv_obj_set_style_pad_gap(grid, LV_DPX(4), LV_STATE_DEFAULT);
        lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        lv_obj_set_style_border_width(grid, 0, LV_STATE_DEFAULT);

        lv_obj_update_layout(card);
        const lv_color_t background = lv_obj_get_style_bg_color(card, LV_PART_MAIN);
        LvglThemeSettings theme;
        lvgl_theme_get_settings(&theme);
        circleColor = theme.is_dark
            ? lv_color_lighten(background, CIRCLE_CONTRAST)
            : lv_color_darken(background, CIRCLE_CONTRAST);
        lvgl_grid_navigation_add(grid);
        loadTimer = lv_timer_create(onLoadTimer, BATCH_PERIOD_MS, this);
    }

    void detach() override {
        stopLoading();
    }

    void work() override {}

    void release() override {}

    void deliver(bool confirmed) override {
        if (onResult == nullptr) {
            return;
        }
        if (confirmed) {
            onResult(encodeUtf8(lvgl_emoji_codepoints[picked]).text, userData);
        } else {
            onResult(nullptr, userData);
        }
    }
};

} // namespace

extern "C" error_t window_manager_emoji_dialog(AppInstanceId app_instance_id, WindowEmojiDialogResultFn on_result, void* user_data) {
    if (app_instance_id == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    DialogContentPtr content(tt::newObject<EmojiDialog>(on_result, user_data));
    if (content == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    return dialog_start_content(app_instance_id, std::move(content));
}
