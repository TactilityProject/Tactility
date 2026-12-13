// SPDX-License-Identifier: Apache-2.0
#define L10N_APP "terminalsettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/terminalsettings/TerminalSettings.h>
#include <Tactility/lvgl/FontFiles.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/settings/TerminalSettings.h>

#include <app/event.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/dialog.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/drivers/display.h>
#include <tactility/log.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/toolbar.h>

#include <iterator>
#include <string>

namespace tt::app::terminalsettings {

extern const ::AppManifest manifest;

namespace {

constexpr auto* TAG = "TerminalSettings";

using settings::terminal::CursorStyle;
using settings::terminal::TerminalSettings;

constexpr int32_t MIN_FONT_SIZE = 8;
constexpr int32_t MAX_FONT_SIZE = 64;
constexpr uint16_t SCROLLBACK_LINES[] = { 0, 100, 500, 1000, 2000 };

struct NamedColour {
    const char* name;
    uint16_t rgb565;
};

constexpr uint16_t BLACK = 0x0000;
constexpr uint16_t WHITE = 0xFFFF;

const NamedColour COLOURS[] = {
    { "White", WHITE },
    { "Light grey", 0xAD55 },
    { "Grey", 0x8410 },
    { "Dark grey", 0x2945 },
    { "Black", BLACK },
    { "Green", 0x07E0 },
    { "Amber", 0xFD20 },
    { "Cyan", 0x07FF },
    { "Navy", 0x0010 },
};

// A monochrome display shows every colour but black as white
const NamedColour MONOCHROME_COLOURS[] = {
    { "White", WHITE },
    { "Black", BLACK },
};

struct Context {
    AppInstanceId appInstanceId;
    TerminalSettings settings {};
    bool monochrome = false;
    bool fontChangeSupported = false;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t saveBit = 0;
    bool downloading = false;
    uint16_t systemFontSize = 0;
    // Cleared when the widgets are deleted, e.g. while a dialog covers the window
    lv_obj_t* fontSizeSpinbox = nullptr;
    lv_obj_t* fontStatus = nullptr;
};

const NamedColour* getColours(const Context* ctx, size_t& count) {
    if (ctx->monochrome) {
        count = std::size(MONOCHROME_COLOURS);
        return MONOCHROME_COLOURS;
    }
    count = std::size(COLOURS);
    return COLOURS;
}

uint32_t findColourIndex(const Context* ctx, uint16_t rgb565) {
    size_t count = 0;
    const auto* colours = getColours(ctx, count);
    for (size_t i = 0; i < count; i++) {
        if (colours[i].rgb565 == rgb565) {
            return i;
        }
    }
    return (ctx->monochrome && rgb565 == BLACK) ? 1 : 0;
}

uint32_t findIndex(const uint16_t* values, size_t count, uint16_t value, uint32_t fallback) {
    for (size_t i = 0; i < count; i++) {
        if (values[i] == value) {
            return i;
        }
    }
    return fallback;
}

// Settings are saved by the app task, never from an LVGL callback.
void requestSave(Context* ctx) {
    task_event_group_signal(ctx->eventGroup, ctx->saveBit);
}

void onClosePressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

uint32_t getSelected(lv_event_t* event) {
    return lv_dropdown_get_selected(static_cast<lv_obj_t*>(lv_event_get_target(event)));
}

void onFontSizeChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    const auto size = static_cast<uint16_t>(lv_spinbox_get_value(static_cast<lv_obj_t*>(lv_event_get_target(event))));
    // The system size is stored as unset, so it follows the system size
    ctx->settings.fontSize = size == ctx->systemFontSize ? 0 : size;
    requestSave(ctx);
}

void onForegroundChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    size_t count = 0;
    ctx->settings.foreground = getColours(ctx, count)[getSelected(event)].rgb565;
    requestSave(ctx);
}

void onBackgroundChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    size_t count = 0;
    ctx->settings.background = getColours(ctx, count)[getSelected(event)].rgb565;
    requestSave(ctx);
}

void onCursorStyleChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->settings.cursorStyle = static_cast<CursorStyle>(getSelected(event));
    requestSave(ctx);
}

void onCursorBlinkChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->settings.cursorBlink = lv_obj_has_state(static_cast<lv_obj_t*>(lv_event_get_target(event)), LV_STATE_CHECKED);
    requestSave(ctx);
}

void onScrollbackChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->settings.scrollbackLines = SCROLLBACK_LINES[getSelected(event)];
    requestSave(ctx);
}

// An unstyled container, so the rows don't paint over the card
lv_obj_t* createRow(lv_obj_t* parent) {
    auto* row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, LV_DPX(8), LV_STATE_DEFAULT);
    lv_obj_set_scrollable(row, false);
    return row;
}

/** A title above a card that holds the settings of one category */
lv_obj_t* createSection(lv_obj_t* parent, const char* title) {
    auto* label = lv_label_create(parent);
    lv_label_set_text(label, title);

    auto* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, LV_DPX(8), LV_STATE_DEFAULT);
    return card;
}

lv_obj_t* createLabel(lv_obj_t* row, const char* text) {
    auto* label = lv_label_create(row);
    lv_label_set_text(label, text);
    lv_obj_set_flex_grow(label, 1);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    return label;
}

lv_obj_t* createDropdownRow(lv_obj_t* card, const char* label, const std::string& options, uint32_t selected, lv_event_cb_t callback, Context* ctx) {
    auto* row = createRow(card);
    createLabel(row, label);
    auto* dropdown = lv_dropdown_create(row);
    lv_obj_set_width(dropdown, LV_PCT(50));
    lv_dropdown_set_options(dropdown, options.c_str());
    lv_dropdown_set_selected(dropdown, selected);
    lv_obj_add_event_cb(dropdown, callback, LV_EVENT_VALUE_CHANGED, ctx);
    return dropdown;
}

void createSwitchRow(lv_obj_t* card, const char* label, bool checked, lv_event_cb_t callback, Context* ctx) {
    auto* row = createRow(card);
    createLabel(row, label);
    auto* sw = lv_switch_create(row);
    lv_obj_set_state(sw, LV_STATE_CHECKED, checked);
    lv_obj_add_event_cb(sw, callback, LV_EVENT_VALUE_CHANGED, ctx);
    // Arrow keys would toggle a switch in the input group, so only its row joins it
    lvgl_grid_navigation_add(row);
}

lv_obj_t* createHint(lv_obj_t* card, const char* text) {
    auto* hint = lv_label_create(card);
    lv_label_set_text(hint, text);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_width(hint, LV_PCT(100));
    lv_obj_set_style_text_font(hint, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
    return hint;
}

const char* getFontStatusText(const Context* ctx) {
    return ctx->downloading ? tr("Downloading the font...") : tr("Applies when the Terminal restarts");
}

void onFontSizeDecrementPressed(lv_event_t* event) {
    lv_spinbox_decrement(static_cast<lv_obj_t*>(lv_event_get_user_data(event)));
}

void onFontSizeIncrementPressed(lv_event_t* event) {
    lv_spinbox_increment(static_cast<lv_obj_t*>(lv_event_get_user_data(event)));
}

lv_obj_t* createStepButton(lv_obj_t* parent, const char* symbol, lv_event_cb_t callback, lv_obj_t* spinbox) {
    auto* button = lv_button_create(parent);
    auto* label = lv_label_create(button);
    lv_label_set_text(label, symbol);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, callback, LV_EVENT_SHORT_CLICKED, spinbox);
    lv_obj_add_event_cb(button, callback, LV_EVENT_LONG_PRESSED_REPEAT, spinbox);
    return button;
}

uint16_t getShownFontSize(const Context* ctx) {
    return ctx->settings.fontSize != 0 ? ctx->settings.fontSize : ctx->systemFontSize;
}

/** [-] [size] [+], in pixels */
lv_obj_t* createFontSizeRow(lv_obj_t* card, Context* ctx) {
    auto* row = createRow(card);
    createLabel(row, tr("Font size"));
    auto* spinbox = lv_spinbox_create(row);
    lv_spinbox_set_range(spinbox, MIN_FONT_SIZE, MAX_FONT_SIZE);
    lv_spinbox_set_digit_format(spinbox, 2, 0);
    lv_spinbox_set_step(spinbox, 1);
    // Wide enough for the digits and the room that the text field keeps for its cursor, so it never scrolls the digits out of view.
    // The size is set before the value, because setting the value scrolls to the cursor using the current size.
    const lv_font_t* font = lv_obj_get_style_text_font(spinbox, LV_PART_MAIN);
    lv_point_t digits_size;
    lv_text_get_size(&digits_size, "00", font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_width(spinbox, digits_size.x + lv_font_get_line_height(font) +
        lv_obj_get_style_pad_left(spinbox, LV_PART_MAIN) + lv_obj_get_style_pad_right(spinbox, LV_PART_MAIN) +
        2 * lv_obj_get_style_border_width(spinbox, LV_PART_MAIN));
    lv_obj_set_style_text_align(spinbox, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_spinbox_set_value(spinbox, getShownFontSize(ctx));
    // The value is changed with the buttons, so the digit cursor isn't shown: no background, and the digit in the text colour
    lv_obj_set_style_bg_opa(spinbox, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_set_style_text_color(spinbox, lv_obj_get_style_text_color(spinbox, LV_PART_MAIN), LV_PART_CURSOR);
    lv_obj_add_event_cb(spinbox, onFontSizeChanged, LV_EVENT_VALUE_CHANGED, ctx);
    auto* decrement = createStepButton(row, LV_SYMBOL_MINUS, onFontSizeDecrementPressed, spinbox);
    lv_obj_move_to_index(decrement, lv_obj_get_index(spinbox));
    createStepButton(row, LV_SYMBOL_PLUS, onFontSizeIncrementPressed, spinbox);
    lvgl_grid_navigation_add(row);
    return spinbox;
}

std::string getColourOptions(const Context* ctx) {
    size_t count = 0;
    const auto* colours = getColours(ctx, count);
    std::string options;
    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            options += "\n";
        }
        options += tr(colours[i].name);
    }
    return options;
}

std::string getScrollbackOptions() {
    std::string options = tr("Off");
    for (size_t i = 1; i < std::size(SCROLLBACK_LINES); i++) {
        options += "\n" + std::to_string(SCROLLBACK_LINES[i]);
    }
    return options;
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, tr("Terminal settings"));
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onClosePressed, ctx);

    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);
    lv_obj_set_style_pad_row(wrapper, LV_DPX(8), LV_STATE_DEFAULT);

    const auto& settings = ctx->settings;

    if (ctx->fontChangeSupported) {
        auto* text = createSection(wrapper, tr("Text"));
        ctx->fontSizeSpinbox = createFontSizeRow(text, ctx);
        ctx->fontStatus = createHint(text, getFontStatusText(ctx));
    }

    auto* colours = createSection(wrapper, tr("Colours"));
    const auto colour_options = getColourOptions(ctx);
    createDropdownRow(colours, tr("Text"), colour_options, findColourIndex(ctx, settings.foreground), onForegroundChanged, ctx);
    createDropdownRow(colours, tr("Background"), colour_options, findColourIndex(ctx, settings.background), onBackgroundChanged, ctx);

    auto* cursor = createSection(wrapper, tr("Cursor"));
    const std::string style_options = std::string(tr("Block")) + "\n" + tr("Underline") + "\n" + tr("Bar");
    createDropdownRow(cursor, tr("Style"), style_options, static_cast<uint32_t>(settings.cursorStyle), onCursorStyleChanged, ctx);
    createSwitchRow(cursor, tr("Blink"), settings.cursorBlink, onCursorBlinkChanged, ctx);

    auto* history = createSection(wrapper, tr("History"));
    createDropdownRow(history, tr("Scrollback lines"), getScrollbackOptions(), findIndex(SCROLLBACK_LINES, std::size(SCROLLBACK_LINES), settings.scrollbackLines, 2), onScrollbackChanged, ctx);
    createHint(history, tr("Applies when the Terminal restarts"));
}

void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->fontSizeSpinbox = nullptr;
    ctx->fontStatus = nullptr;
}

void updateFontWidgets(Context* ctx) {
    lvgl_lock();
    if (ctx->fontSizeSpinbox != nullptr) {
        lv_spinbox_set_value(ctx->fontSizeSpinbox, getShownFontSize(ctx));
    }
    if (ctx->fontStatus != nullptr) {
        lv_label_set_text(ctx->fontStatus, getFontStatusText(ctx));
    }
    lvgl_unlock();
}

/**
 * Fonts of other sizes are made from the TTF of the system's monospace font, which isn't part of the firmware.
 * Downloads it when needed. Without it, the font size goes back to the system size.
 * @param[in] stopBits bits of the event group that cancel the download
 */
void ensureMonoFontFile(Context* ctx, uint32_t stopBits) {
    lvgl_lock();
    const uint16_t fontSize = ctx->settings.fontSize;
    lvgl_unlock();
    if (fontSize == 0 || !lvgl::getFontConfiguration().monoFontPath.empty()) {
        return;
    }
    const RemoteAsset* asset = lvgl::findSystemFontFile(lvgl::SYSTEM_FONT_MONO);
    if (asset == nullptr || lvgl::isSystemFontFileAvailable(*asset)) {
        return;
    }

    lvgl_lock();
    ctx->downloading = true;
    lvgl_unlock();
    updateFontWidgets(ctx);
    const error_t error = lvgl::downloadSystemFontFile(*asset, ctx->eventGroup, stopBits);
    lvgl_lock();
    ctx->downloading = false;
    if (error != ERROR_NONE) {
        ctx->settings.fontSize = 0;
    }
    lvgl_unlock();
    // Canceled means that the app closes, so there's nothing to tell
    if (error != ERROR_NONE && error != ERROR_INVALID_STATE) {
        const char* buttons[] = { tr("OK") };
        window_manager_alert_dialog(ctx->appInstanceId, tr("Font size"), tr("The font couldn't be downloaded. Check the internet connection."), buttons, 1, nullptr, nullptr);
    }
    updateFontWidgets(ctx);
}

/** Saves the settings when they changed since the last save. A failed save is tried again with the next one. */
void saveChanges(Context* ctx, TerminalSettings& saved) {
    // LVGL callbacks change the settings under the LVGL lock
    lvgl_lock();
    const TerminalSettings settings = ctx->settings;
    lvgl_unlock();
    if (settings == saved) {
        return;
    }
    if (settings::terminal::save(settings)) {
        saved = settings;
    } else {
        LOG_E(TAG, "Failed to save the settings");
    }
}

bool closeRequested(AppEventSubscription* sub) {
    bool close = false;
    AppEvent event {};
    while (app_event_poll(sub, &event) == ERROR_NONE) {
        if (event.type == APP_EVENT_CLOSE) {
            close = true;
        }
    }
    return close;
}

bool isMonochrome() {
    Device* display = nullptr;
    if (device_get_first_active_by_type(&DISPLAY_TYPE, &display) != ERROR_NONE) {
        return false;
    }
    const bool monochrome = display_get_color_format(display) == DISPLAY_COLOR_FORMAT_MONOCHROME;
    device_put(display);
    return monochrome;
}

int32_t appMain(int, char**) {
    Context ctx {};
    ctx.appInstanceId = app_scheduler_current_app_id();
    ctx.settings = settings::terminal::get();
    ctx.monochrome = isMonochrome();
    ctx.fontChangeSupported = lvgl::isFontChangeSupported();
    ctx.systemFontSize = lvgl::getFontConfiguration().defaultSize;

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    check(task_event_group_claim_bit(&event_group, &ctx.saveBit) == ERROR_NONE);
    ctx.eventGroup = &event_group;

    // Taken before the widgets exist, as their callbacks change the settings
    TerminalSettings saved = ctx.settings;
    WindowId window = window_manager_create_ext(ctx.appInstanceId, createWidgets, destroyWidgets, &ctx);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    bool shouldClose = false;
    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&event_group, &flags, portMAX_DELAY);

        // A close that arrived with the change skips the download
        shouldClose = closeRequested(&sub);
        if ((flags & ctx.saveBit) != 0 && !shouldClose) {
            // Closing the app cancels the download
            ensureMonoFontFile(&ctx, sub.bit);
            shouldClose = closeRequested(&sub);
            saveChanges(&ctx, saved);
        }
    }

    // Remove the window first: it waits for and destroys the widgets, so no LVGL callback can
    // signal the event group after it has been destroyed.
    window_manager_remove(window);
    saveChanges(&ctx, saved);

    task_event_group_release_bit(&event_group, ctx.saveBit);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

void start() {
    AppStartContext context = app_start_context_for_manifest(&manifest);
    AppInstanceId instanceId = 0;
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.terminalsettings",
    .name = "Terminal settings",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace tt::app::terminalsettings
