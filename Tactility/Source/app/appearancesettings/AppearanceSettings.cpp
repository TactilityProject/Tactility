#define L10N_APP "appearancesettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/lvgl/Lvgl.h>
#include <Tactility/lvgl/Theme.h>
#include <lvgl_window_manager/system_bars.h>
#include <Tactility/lvgl/FontSizes.h>
#include <Tactility/settings/AppearanceSettings.h>
#include <Tactility/settings/LauncherSettings.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/dialog.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/log.h>

#include <lvgl.h>
#include <lvgl/fonts.h>
#include <lvgl/icons/shared.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/chip.h>
#include <lvgl/widgets/sliderbox.h>
#include <lvgl/widgets/toolbar.h>

#include <atomic>
#include <string>

namespace tt::app::appearancesettings {

constexpr auto* TAG = "AppearanceSettings";

/** The shortest side of a display that can show several windows, in pixels */

extern const ::AppManifest manifest;

namespace {

constexpr size_t COLOR_COUNT = 3;
constexpr const char* COLOR_TITLES[COLOR_COUNT] = { tr_noop("Primary color"), tr_noop("Secondary color"), tr_noop("Error color") };
// In tint level order (see settings::appearance::getSurfaceTintChroma())
constexpr const char* SURFACE_TINT_NAMES[settings::appearance::SURFACE_TINT_LEVEL_COUNT] = { tr_noop("Low"), tr_noop("Medium"), tr_noop("High") };

// In the order of settings::launcher::Background
constexpr const char* BACKGROUND_NAMES[settings::launcher::BACKGROUND_COUNT] = { tr_noop("None"), tr_noop("Swell"), tr_noop("Dunes"), tr_noop("Ripples"), tr_noop("Tide lines"), tr_noop("Current") };

struct ColorRowWidgets {
    lv_obj_t* row = nullptr;
    lv_obj_t* swatch = nullptr;
};

struct Context {
    uint32_t appInstanceId = 0;
    WindowId window = 0;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t selectColorBit = 0;
    uint32_t applyBit = 0;
    uint32_t fontsBit = 0;
    uint32_t systemBarsBit = 0;

    settings::appearance::AppearanceSettings savedSettings;
    /** Accessed with the LVGL lock held */
    settings::appearance::AppearanceSettings pendingSettings;
    settings::launcher::LauncherSettings savedSystemBars {};
    /** The device's configuration lets the user choose how windows are shown */
    bool windowsChoosable = false;
    /** What the chips show. Accessed with the LVGL lock held. */
    settings::launcher::LauncherSettings pendingSystemBars {};
    std::atomic<bool> applying = false;
    /** Whether the Fonts app is registered, which opens from here */
    bool hasFontSettings = false;
    /** The colour that the selection dialog is for */
    size_t selectColorIndex = 0;
    /** Signaled by the colour dialog, which stores its result in colorResult and colorPicked first */
    uint32_t colorResultBit = 0;
    WindowColorDialogResult colorResult = WINDOW_COLOR_DIALOG_DISMISSED;
    uint32_t colorPicked = 0;

    /** The scroll position of the content, kept while e.g. a selection dialog covers the window. Accessed with the LVGL lock held. */
    int32_t contentScrollY = 0;

    // Valid while the window is shown
    lv_obj_t* applyButton = nullptr;
    lv_obj_t* spinner = nullptr;
    lv_obj_t* lightChip = nullptr;
    lv_obj_t* darkChip = nullptr;
    lv_obj_t* spacingSlider = nullptr;
    lv_obj_t* sizeSlider = nullptr;
    lv_obj_t* regularThemeChip = nullptr;
    lv_obj_t* monoThemeChip = nullptr;
    // Shown for the regular theme: the "Theme Colors" title and card
    lv_obj_t* colorsTitle = nullptr;
    lv_obj_t* colorsCard = nullptr;
    ColorRowWidgets colorRows[COLOR_COUNT];
    lv_obj_t* surfaceTintRow = nullptr;
    lv_obj_t* surfaceTintChips[settings::appearance::SURFACE_TINT_LEVEL_COUNT] = {};
    /** The display can only show the mono theme */
    bool isMonoDisplay = false;
    // Windows and system bars, which are applied right away instead of with the Apply button. NULL when the display has no choice.
    lv_obj_t* fullScreenChip = nullptr;
    lv_obj_t* floatingChip = nullptr;
    lv_obj_t* openWindowsRow = nullptr;
    lv_obj_t* openMaximizedChip = nullptr;
    lv_obj_t* openFloatingChip = nullptr;
    lv_obj_t* backgroundRow = nullptr;
    lv_obj_t* backgroundChips[settings::launcher::BACKGROUND_COUNT] = {};
    lv_obj_t* systemBarsAutoChip = nullptr;
    lv_obj_t* systemBarsCustomChip = nullptr;
    lv_obj_t* portraitRow = nullptr;
    lv_obj_t* portraitSplitChip = nullptr;
    lv_obj_t* portraitSideChip = nullptr;
    lv_obj_t* landscapeRow = nullptr;
    lv_obj_t* landscapeSplitChip = nullptr;
    lv_obj_t* landscapeSideChip = nullptr;
    lv_obj_t* alignLeftChip = nullptr;
    lv_obj_t* alignRightChip = nullptr;
};

void setHidden(lv_obj_t* object, bool hidden) {
    if (hidden) {
        lv_obj_set_hidden(object, true);
    } else {
        lv_obj_set_hidden(object, false);
    }
}

bool isDeviceDefaultDark() {
    LvglThemeSettings defaults;
    lvgl_theme_get_default_settings(&defaults);
    return defaults.is_dark;
}

uint8_t getSpacing(const settings::appearance::AppearanceSettings& settings) {
    LvglThemeSettings defaults;
    lvgl_theme_get_default_settings(&defaults);
    return settings.spacing.value_or(defaults.spacing);
}

uint8_t getSize(const settings::appearance::AppearanceSettings& settings) {
    LvglThemeSettings defaults;
    lvgl_theme_get_default_settings(&defaults);
    return settings.size.value_or(defaults.size);
}

bool isDark(const settings::appearance::AppearanceSettings& settings) {
    switch (settings.themeMode) {
        case settings::appearance::ThemeMode::Light:
            return false;
        case settings::appearance::ThemeMode::Dark:
            return true;
        default:
            return isDeviceDefaultDark();
    }
}

void setChecked(lv_obj_t* object, bool checked) {
    if (checked) {
        lv_obj_add_state(object, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(object, LV_STATE_CHECKED);
    }
}

void updateColorRow(Context* ctx, size_t index);
uint32_t getDefaultColor(size_t index);

void updateSurfaceTintRow(Context* ctx) {
    if (ctx->surfaceTintRow == nullptr) {
        return;
    }
    const auto& settings = ctx->pendingSettings;
    for (uint8_t i = 0; i < settings::appearance::SURFACE_TINT_LEVEL_COUNT; i++) {
        setChecked(ctx->surfaceTintChips[i], settings.surfaceTintLevel == i);
    }
}

void updateThemeWidgets(Context* ctx) {
    const bool dark = isDark(ctx->pendingSettings);
    setChecked(ctx->lightChip, !dark);
    setChecked(ctx->darkChip, dark);
    if (ctx->spacingSlider != nullptr) {
        lvgl_sliderbox_set_value(ctx->spacingSlider, getSpacing(ctx->pendingSettings), LV_ANIM_OFF);
        lvgl_sliderbox_set_value(ctx->sizeSlider, getSize(ctx->pendingSettings), LV_ANIM_OFF);
    }
    if (ctx->regularThemeChip != nullptr) {
        setChecked(ctx->regularThemeChip, !ctx->pendingSettings.monoTheme);
        setChecked(ctx->monoThemeChip, ctx->pendingSettings.monoTheme);
    }
    // The mono theme doesn't use colours
    if (ctx->colorsCard != nullptr) {
        setHidden(ctx->colorsTitle, ctx->pendingSettings.monoTheme);
        setHidden(ctx->colorsCard, ctx->pendingSettings.monoTheme);
        for (size_t i = 0; i < COLOR_COUNT; i++) {
            updateColorRow(ctx, i);
        }
    }
    updateSurfaceTintRow(ctx);
}

/** Updates the widgets to the pending settings. Requires the LVGL lock. */
void updateWidgets(Context* ctx) {
    const bool applying = ctx->applying;
    setHidden(ctx->applyButton, applying || ctx->pendingSettings == ctx->savedSettings);
    setHidden(ctx->spinner, !applying);
    updateThemeWidgets(ctx);
}

void setDark(Context* ctx, bool dark) {
    // The device default is kept when it matches, so it doesn't count as a change
    if (dark == isDeviceDefaultDark()) {
        ctx->pendingSettings.themeMode = settings::appearance::ThemeMode::DeviceDefault;
    } else {
        ctx->pendingSettings.themeMode = dark ? settings::appearance::ThemeMode::Dark : settings::appearance::ThemeMode::Light;
    }
    updateWidgets(ctx);
}

void onLightPressed(lv_event_t* event) {
    setDark(static_cast<Context*>(lv_event_get_user_data(event)), false);
}

void onDarkPressed(lv_event_t* event) {
    setDark(static_cast<Context*>(lv_event_get_user_data(event)), true);
}

void onSpacingChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    LvglThemeSettings defaults;
    lvgl_theme_get_default_settings(&defaults);
    const auto value = static_cast<uint8_t>(lvgl_sliderbox_get_value(ctx->spacingSlider));
    // The device default is kept when it matches, so it doesn't count as a change
    ctx->pendingSettings.spacing = value == defaults.spacing ? std::nullopt : std::optional<uint8_t>(value);
    updateWidgets(ctx);
}

void onSizeChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    LvglThemeSettings defaults;
    lvgl_theme_get_default_settings(&defaults);
    const auto value = static_cast<uint8_t>(lvgl_sliderbox_get_value(ctx->sizeSlider));
    ctx->pendingSettings.size = value == defaults.size ? std::nullopt : std::optional<uint8_t>(value);
    updateWidgets(ctx);
}

void onRegularThemePressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingSettings.monoTheme = false;
    updateWidgets(ctx);
}

void onMonoThemePressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingSettings.monoTheme = true;
    updateWidgets(ctx);
}

void onSurfaceTintPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingSettings.surfaceTintLevel = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event))));
    updateWidgets(ctx);
}

void onAnimationsChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* animations_switch = static_cast<lv_obj_t*>(lv_event_get_target(event));
    ctx->pendingSettings.animationsEnabled = lv_obj_has_state(animations_switch, LV_STATE_CHECKED);
    updateWidgets(ctx);
}

std::optional<uint32_t>& getColor(settings::appearance::AppearanceSettings& settings, size_t index) {
    switch (index) {
        case 0:
            return settings.primaryColor;
        case 1:
            return settings.secondaryColor;
        default:
            return settings.errorColor;
    }
}

uint32_t getDefaultColor(size_t index) {
    LvglThemeSettings defaults;
    lvgl_theme_get_default_settings(&defaults);
    const lv_color_t color = index == 0 ? defaults.color_primary : (index == 1 ? defaults.color_secondary : defaults.color_error);
    return lv_color_to_u32(color) & 0xFFFFFF;
}

void updateColorRow(Context* ctx, size_t index) {
    const auto& widgets = ctx->colorRows[index];
    const auto& color = getColor(ctx->pendingSettings, index);
    const uint32_t shown = color.has_value() ? *color : getDefaultColor(index);
    lv_obj_set_style_bg_color(widgets.swatch, lv_color_hex(shown), LV_STATE_DEFAULT);
}

void onColorButtonPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* button = static_cast<lv_obj_t*>(lv_event_get_target(event));
    ctx->selectColorIndex = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(button));
    task_event_group_signal(ctx->eventGroup, ctx->selectColorBit);
}

void onApplyPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->applyBit);
}

void onFontsPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->fontsBit);
}

/** An unstyled row, so it doesn't paint over the card. Its items are spaced like the card's content. */
lv_obj_t* createRow(lv_obj_t* parent) {
    auto* row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, lv_obj_get_style_pad_column(parent, LV_PART_MAIN), LV_STATE_DEFAULT);
    lv_obj_set_scrollable(row, false);
    return row;
}

/** A title above a card, and the card */
lv_obj_t* createSection(lv_obj_t* parent, const char* title) {
    auto* title_label = lv_label_create(parent);
    lv_label_set_text(title_label, title);

    auto* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    return card;
}

/** A row with a title. Its other items move to the next line when they don't fit next to the title. */
lv_obj_t* createLabeledRow(lv_obj_t* parent, const char* text) {
    auto* row = createRow(parent);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    auto* label = lv_label_create(row);
    lv_label_set_text(label, text);
    // The items move to the next line before the title gets narrower than its text
    lv_obj_update_layout(label);
    lv_obj_set_style_min_width(label, lv_obj_get_width(label), LV_STATE_DEFAULT);
    lv_obj_set_style_max_width(label, LV_PCT(100), LV_STATE_DEFAULT);
    lv_obj_set_flex_grow(label, 1);
    // The keys move between the rows, and left and right between the row's items
    lvgl_grid_navigation_add(row);
    return row;
}

lv_obj_t* createChip(lv_obj_t* parent, const char* text, lv_event_cb_t callback, Context* ctx) {
    auto* chip = lvgl_chip_create(parent);
    auto* label = lv_label_create(chip);
    lv_label_set_text(label, text);
    lv_obj_add_event_cb(chip, callback, LV_EVENT_SHORT_CLICKED, ctx);
    return chip;
}

ColorRowWidgets createColorRow(lv_obj_t* parent, size_t index, Context* ctx) {
    ColorRowWidgets widgets;
    // "Title        [swatch] [Change]"
    widgets.row = createLabeledRow(parent, tr(COLOR_TITLES[index]));

    // The colour preview: its colour is the setting, its border uses the theme's text colour
    widgets.swatch = lv_obj_create(widgets.row);
    lv_obj_remove_style_all(widgets.swatch);
    lv_obj_set_scrollable(widgets.swatch, false);
    lv_obj_set_clickable(widgets.swatch, false);
    lv_obj_set_style_bg_opa(widgets.swatch, LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(widgets.swatch, 1, LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(widgets.swatch, lv_obj_get_style_text_color(widgets.swatch, LV_PART_MAIN), LV_STATE_DEFAULT);
    lv_obj_set_style_radius(widgets.swatch, LV_DPX(4), LV_STATE_DEFAULT);

    auto* button = lv_button_create(widgets.row);
    auto* button_icon = lv_label_create(button);
    lv_obj_set_style_text_font(button_icon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(button_icon, LVGL_ICON_SHARED_PALETTE);
    lv_obj_set_user_data(button, reinterpret_cast<void*>(static_cast<uintptr_t>(index)));
    lv_obj_add_event_cb(button, onColorButtonPressed, LV_EVENT_SHORT_CLICKED, ctx);

    // As high as the button
    lv_obj_update_layout(button);
    const int32_t swatch_size = lv_obj_get_height(button);
    lv_obj_set_size(widgets.swatch, swatch_size, swatch_size);
    return widgets;
}

void createThemeCard(lv_obj_t* parent, Context* ctx) {
    auto* card = createSection(parent, tr("Theme"));

    auto* mode_row = createLabeledRow(card, tr("Mode"));
    ctx->lightChip = createChip(mode_row, tr("Light"), onLightPressed, ctx);
    ctx->darkChip = createChip(mode_row, tr("Dark"), onDarkPressed, ctx);

    // Monochrome and greyscale displays always use the mono theme, and it doesn't use colours
    if (!ctx->isMonoDisplay) {
        auto* style_row = createLabeledRow(card, tr("Style"));
        ctx->regularThemeChip = createChip(style_row, tr("Regular"), onRegularThemePressed, ctx);
        ctx->monoThemeChip = createChip(style_row, tr("Mono"), onMonoThemePressed, ctx);
    }

    // 0% is compact and 100% is regular
    lv_label_set_text(lv_label_create(card), tr("Spacing (%)"));
    ctx->spacingSlider = lvgl_sliderbox_create(card, 0, settings::appearance::MAX_SPACING, settings::appearance::SPACING_STEP, getSpacing(ctx->pendingSettings));
    lv_obj_set_width(ctx->spacingSlider, LV_PCT(100));
    lvgl_sliderbox_add_value_changed_cb(ctx->spacingSlider, onSpacingChanged, ctx);

    lv_label_set_text(lv_label_create(card), tr("Size (%)"));
    ctx->sizeSlider = lvgl_sliderbox_create(card, 0, settings::appearance::MAX_SIZE, settings::appearance::SIZE_STEP, getSize(ctx->pendingSettings));
    lv_obj_set_width(ctx->sizeSlider, LV_PCT(100));
    lvgl_sliderbox_add_value_changed_cb(ctx->sizeSlider, onSizeChanged, ctx);

    auto* animations_row = createLabeledRow(card, tr("Animations"));
    auto* animations_switch = lv_switch_create(animations_row);
    setChecked(animations_switch, ctx->pendingSettings.animationsEnabled);
    lv_obj_add_event_cb(animations_switch, onAnimationsChanged, LV_EVENT_VALUE_CHANGED, ctx);
}

void updateSystemBarsWidgets(Context* ctx) {
    using settings::launcher::SystemBarsLayout;
    const auto& settings = ctx->pendingSystemBars;
    const bool custom = settings.systemBarsMode == settings::launcher::SystemBarsMode::Custom;
    if (ctx->fullScreenChip != nullptr) {
        setChecked(ctx->fullScreenChip, !settings.stackedWindows);
        setChecked(ctx->floatingChip, settings.stackedWindows);
        setHidden(ctx->openWindowsRow, !settings.stackedWindows);
        setChecked(ctx->openMaximizedChip, settings.openMaximized);
        setChecked(ctx->openFloatingChip, !settings.openMaximized);
    }
    if (ctx->backgroundRow != nullptr) {
        // The mono theme has no background
        setHidden(ctx->backgroundRow, !settings.stackedWindows || ctx->savedSettings.monoTheme);
        for (uint8_t i = 0; i < settings::launcher::BACKGROUND_COUNT; i++) {
            setChecked(ctx->backgroundChips[i], static_cast<uint8_t>(settings.background) == i);
        }
    }
    setChecked(ctx->alignLeftChip, settings.alignment == settings::launcher::SystemBarsAlignment::Left);
    setChecked(ctx->alignRightChip, settings.alignment == settings::launcher::SystemBarsAlignment::Right);
    if (ctx->systemBarsAutoChip != nullptr) {
        setChecked(ctx->systemBarsAutoChip, !custom);
        setChecked(ctx->systemBarsCustomChip, custom);
    }
    // The layouts per orientation are only used with the Custom mode. Orientations with a fixed layout have no row.
    if (ctx->portraitRow != nullptr) {
        setHidden(ctx->portraitRow, !custom);
        setChecked(ctx->portraitSplitChip, settings.portraitLayout == SystemBarsLayout::Split);
        setChecked(ctx->portraitSideChip, settings.portraitLayout == SystemBarsLayout::Side);
    }
    if (ctx->landscapeRow != nullptr) {
        setHidden(ctx->landscapeRow, !custom);
        setChecked(ctx->landscapeSplitChip, settings.landscapeLayout == SystemBarsLayout::Split);
        setChecked(ctx->landscapeSideChip, settings.landscapeLayout == SystemBarsLayout::Side);
    }
}

void onSystemBarsChipPressed(lv_event_t* event) {
    using settings::launcher::SystemBarsLayout;
    using settings::launcher::SystemBarsMode;
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* chip = lv_event_get_target_obj(event);
    auto& settings = ctx->pendingSystemBars;
    if (chip == ctx->fullScreenChip || chip == ctx->floatingChip) {
        settings.stackedWindows = chip == ctx->floatingChip;
    } else if (chip == ctx->openMaximizedChip || chip == ctx->openFloatingChip) {
        settings.openMaximized = chip == ctx->openMaximizedChip;
    } else if (chip == ctx->alignLeftChip || chip == ctx->alignRightChip) {
        settings.alignment = chip == ctx->alignRightChip ? settings::launcher::SystemBarsAlignment::Right : settings::launcher::SystemBarsAlignment::Left;
    } else if (chip == ctx->systemBarsAutoChip || chip == ctx->systemBarsCustomChip) {
        settings.systemBarsMode = chip == ctx->systemBarsCustomChip ? SystemBarsMode::Custom : SystemBarsMode::Auto;
    } else if (chip == ctx->portraitSplitChip || chip == ctx->portraitSideChip) {
        settings.portraitLayout = chip == ctx->portraitSideChip ? SystemBarsLayout::Side : SystemBarsLayout::Split;
    } else {
        settings.landscapeLayout = chip == ctx->landscapeSideChip ? SystemBarsLayout::Side : SystemBarsLayout::Split;
    }
    updateSystemBarsWidgets(ctx);
    task_event_group_signal(ctx->eventGroup, ctx->systemBarsBit);
}

void onBackgroundChipPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingSystemBars.background = static_cast<settings::launcher::Background>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event))));
    updateSystemBarsWidgets(ctx);
    task_event_group_signal(ctx->eventGroup, ctx->systemBarsBit);
}

void createWindowsCard(lv_obj_t* parent, Context* ctx) {
    ctx->fullScreenChip = nullptr;
    ctx->floatingChip = nullptr;
    ctx->openWindowsRow = nullptr;
    ctx->openMaximizedChip = nullptr;
    ctx->openFloatingChip = nullptr;
    ctx->backgroundRow = nullptr;
    // Without it, a mode from the settings file couldn't be changed back
    if (!ctx->windowsChoosable && !ctx->pendingSystemBars.stackedWindows) {
        return;
    }
    auto* card = createSection(parent, tr("Windows"));
    auto* row = createLabeledRow(card, tr("Show apps"));
    ctx->fullScreenChip = createChip(row, tr("Full screen"), onSystemBarsChipPressed, ctx);
    ctx->floatingChip = createChip(row, tr("Floating"), onSystemBarsChipPressed, ctx);
    ctx->openWindowsRow = createLabeledRow(card, tr("Open apps"));
    ctx->openMaximizedChip = createChip(ctx->openWindowsRow, tr("Maximized"), onSystemBarsChipPressed, ctx);
    ctx->openFloatingChip = createChip(ctx->openWindowsRow, tr("In a window"), onSystemBarsChipPressed, ctx);

    if (!ctx->isMonoDisplay) {
        ctx->backgroundRow = createLabeledRow(card, tr("Background"));
        for (uint8_t i = 0; i < settings::launcher::BACKGROUND_COUNT; i++) {
            ctx->backgroundChips[i] = createChip(ctx->backgroundRow, tr(BACKGROUND_NAMES[i]), onBackgroundChipPressed, ctx);
            lv_obj_set_user_data(ctx->backgroundChips[i], reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        }
    }
}

void createSystemBarsCard(lv_obj_t* parent, Context* ctx) {
    using settings::launcher::SystemBarsCapability;
    // The device's configuration can fix the layout per orientation, which leaves nothing to choose for it
    const auto capabilities = settings::launcher::getSystemBarsCapabilities();
    const bool portrait_choosable = capabilities.portrait == SystemBarsCapability::Any;
    const bool landscape_choosable = capabilities.landscape == SystemBarsCapability::Any;
    // Stale pointers from a previous build of the window must not match new widgets
    ctx->portraitRow = nullptr;
    ctx->portraitSplitChip = nullptr;
    ctx->portraitSideChip = nullptr;
    ctx->landscapeRow = nullptr;
    ctx->landscapeSplitChip = nullptr;
    ctx->landscapeSideChip = nullptr;
    ctx->systemBarsAutoChip = nullptr;
    ctx->systemBarsCustomChip = nullptr;

    auto* card = createSection(parent, tr("System Bars"));

    auto* align_row = createLabeledRow(card, tr("Align"));
    ctx->alignLeftChip = createChip(align_row, tr("Left"), onSystemBarsChipPressed, ctx);
    ctx->alignRightChip = createChip(align_row, tr("Right"), onSystemBarsChipPressed, ctx);

    if (portrait_choosable || landscape_choosable) {
        auto* mode_row = createLabeledRow(card, tr("Layout"));
        ctx->systemBarsAutoChip = createChip(mode_row, tr("Auto"), onSystemBarsChipPressed, ctx);
        ctx->systemBarsCustomChip = createChip(mode_row, tr("Custom"), onSystemBarsChipPressed, ctx);
    }

    if (portrait_choosable) {
        ctx->portraitRow = createLabeledRow(card, tr("Portrait"));
        ctx->portraitSplitChip = createChip(ctx->portraitRow, tr("Split"), onSystemBarsChipPressed, ctx);
        ctx->portraitSideChip = createChip(ctx->portraitRow, tr("Side"), onSystemBarsChipPressed, ctx);
    }

    if (landscape_choosable) {
        ctx->landscapeRow = createLabeledRow(card, tr("Landscape"));
        ctx->landscapeSplitChip = createChip(ctx->landscapeRow, tr("Split"), onSystemBarsChipPressed, ctx);
        ctx->landscapeSideChip = createChip(ctx->landscapeRow, tr("Side"), onSystemBarsChipPressed, ctx);
    }

    updateSystemBarsWidgets(ctx);
}

void createColorsCard(lv_obj_t* parent, Context* ctx) {
    ctx->colorsTitle = lv_label_create(parent);
    lv_label_set_text(ctx->colorsTitle, tr("Theme Colors"));

    auto* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    ctx->colorsCard = card;

    for (size_t i = 0; i < COLOR_COUNT; i++) {
        ctx->colorRows[i] = createColorRow(card, i, ctx);
    }
    // How strongly the primary colour tints the backgrounds and cards
    ctx->surfaceTintRow = createLabeledRow(card, tr("Surface tint"));
    for (uint8_t level = 0; level < settings::appearance::SURFACE_TINT_LEVEL_COUNT; level++) {
        ctx->surfaceTintChips[level] = createChip(ctx->surfaceTintRow, tr(SURFACE_TINT_NAMES[level]), onSurfaceTintPressed, ctx);
        lv_obj_set_user_data(ctx->surfaceTintChips[level], reinterpret_cast<void*>(static_cast<uintptr_t>(level)));
    }
}

/** Keeps the scroll position for when the window is shown again */
void onContentDeleted(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->contentScrollY = lv_obj_get_scroll_y(lv_event_get_current_target_obj(event));
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = window_manager_toolbar_create(parent, ctx->appInstanceId, tr("Appearance"));
    ctx->spinner = lvgl_toolbar_add_spinner_action(toolbar);
    ctx->applyButton = lvgl_toolbar_add_image_button_action(toolbar, LV_SYMBOL_OK, onApplyPressed, ctx);

    auto* content = lv_obj_create(parent);
    lv_obj_add_event_cb(content, onContentDeleted, LV_EVENT_DELETE, ctx);
    lv_obj_set_width(content, LV_PCT(100));
    lv_obj_set_flex_grow(content, 1);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_border_width(content, 0, LV_STATE_DEFAULT);

    const auto color_format = lv_display_get_color_format(lv_obj_get_display(parent));
    ctx->isMonoDisplay = color_format == LV_COLOR_FORMAT_I1 || color_format == LV_COLOR_FORMAT_L8;
    createThemeCard(content, ctx);
    // Monochrome and greyscale displays always use the mono theme, which doesn't use colours
    if (!ctx->isMonoDisplay) {
        createColorsCard(content, ctx);
    }
    createWindowsCard(content, ctx);
    createSystemBarsCard(content, ctx);

    // The fonts are changed in an app of their own
    if (ctx->hasFontSettings) {
        auto* fonts_card = createSection(content, tr("Fonts"));
        auto* fonts_row = createLabeledRow(fonts_card, tr("Manage fonts"));
        auto* fonts_button = lv_button_create(fonts_row);
        lv_label_set_text(lv_label_create(fonts_button), LV_SYMBOL_RIGHT);
        lv_obj_add_event_cb(fonts_button, onFontsPressed, LV_EVENT_SHORT_CLICKED, ctx);
    }

    updateWidgets(ctx);

    // The window is rebuilt when it's shown again, e.g. after a selection dialog
    lv_obj_update_layout(content);
    lv_obj_scroll_to_y(content, ctx->contentScrollY, LV_ANIM_OFF);
}

/** Shows the current state, when the window is shown */
void showWindow(Context* ctx) {
    WindowContent content {};
    if (window_manager_begin(ctx->window, &content)) {
        if (content.is_new) {
            createWidgets(content.root, ctx);
        } else {
            updateWidgets(ctx);
            updateSystemBarsWidgets(ctx);
        }
        window_manager_end(ctx->window);
    }
}

/** Saves the system bars settings and shows the system bars with them */
void applySystemBars(Context* ctx) {
    lvgl_lock();
    const auto settings = ctx->pendingSystemBars;
    lvgl_unlock();
    if (!settings::launcher::save(settings)) {
        LOG_E(TAG, "Failed to save system bars settings");
        lvgl_lock();
        // Another chip can be pressed while saving, which has its own save
        if (ctx->pendingSystemBars == settings) {
            ctx->pendingSystemBars = ctx->savedSystemBars;
        }
        lvgl_unlock();
        dialog::alert(ctx->appInstanceId, tr("Error"), tr("The settings could not be saved."));
        return;
    }
    ctx->savedSystemBars = settings;
    // LVGL reads the saved settings when it starts
    if (lvgl_try_lock(portMAX_DELAY)) {
        lvgl::applySystemBarsSettings(settings);
        lvgl_unlock();
    }
    window_manager_set_open_maximized(settings.openMaximized);
    window_manager_set_mode(settings.stackedWindows ? WINDOW_MODE_STACKED : WINDOW_MODE_SINGLE);
}

void startApply(Context* ctx) {
    if (ctx->applying) {
        return;
    }
    // The Fonts app saves the font fields itself, and its result can arrive after this. Saved settings that can't be read
    // would otherwise replace its fonts with the defaults.
    settings::appearance::AppearanceSettings persisted;
    if (!settings::appearance::loadOrGetDefaultIfMissing(persisted)) {
        LOG_E(TAG, "Failed to read the settings");
        const char* buttons[] = { tr("OK") };
        window_manager_alert_dialog(ctx->appInstanceId, tr("Appearance"), tr("The settings could not be saved."), buttons, 1, nullptr, nullptr);
        return;
    }
    lvgl_lock();
    ctx->applying = true;
    auto applied_settings = ctx->pendingSettings;
    lvgl_unlock();
    showWindow(ctx);
    applied_settings.fontSize = persisted.fontSize;
    applied_settings.regularFontPath = persisted.regularFontPath;
    applied_settings.monoFontPath = persisted.monoFontPath;

    if (!settings::appearance::save(applied_settings)) {
        // Settings that aren't saved would revert on the next boot: keep the changes pending for a retry
        LOG_E(TAG, "Failed to save settings");
        ctx->applying = false;
        return;
    }
    lvgl_lock();
    ctx->savedSettings = applied_settings;
    ctx->applying = false;
    lvgl_unlock();

    // The window is rebuilt from the saved settings when LVGL starts again
    LOG_I(TAG, "Restarting LVGL with the new settings");
    lvgl::stop();
    lvgl::configureTheme(applied_settings);
    lvgl::loadFonts(lvgl::getFontConfiguration());
    lvgl::start();
}

void startColorSelection(Context* ctx) {
    if (ctx->applying) {
        return;
    }
    lvgl_lock();
    const auto& color = getColor(ctx->pendingSettings, ctx->selectColorIndex);
    const uint32_t current = color.has_value() ? *color : getDefaultColor(ctx->selectColorIndex);
    lvgl_unlock();
    const WindowColorDialogOptions options {
        .title = tr(COLOR_TITLES[ctx->selectColorIndex]),
        .color = current,
        .show_default_button = true,
    };
    window_manager_color_dialog(ctx->appInstanceId, &options, [](WindowColorDialogResult result, uint32_t color, void* userData) {
        auto* ctx = static_cast<Context*>(userData);
        ctx->colorResult = result;
        ctx->colorPicked = color;
        task_event_group_signal(ctx->eventGroup, ctx->colorResultBit);
    }, ctx);
}

void onColorSelectionResult(Context* ctx) {
    if (ctx->colorResult == WINDOW_COLOR_DIALOG_DISMISSED) {
        return;
    }
    lvgl_lock();
    auto& color = getColor(ctx->pendingSettings, ctx->selectColorIndex);
    if (ctx->colorResult == WINDOW_COLOR_DIALOG_DEFAULT) {
        color.reset();
    } else {
        color = ctx->colorPicked;
    }
    lvgl_unlock();
}

int32_t appMain(int argc, char* argv[]) {
    Context ctx;
    ctx.appInstanceId = app_scheduler_current_app_id();
    ctx.savedSettings = settings::appearance::loadOrGetDefault();
    ctx.pendingSettings = ctx.savedSettings;
    ctx.savedSystemBars = settings::launcher::loadOrGetDefault();
    ctx.pendingSystemBars = ctx.savedSystemBars;
    ctx.windowsChoosable = settings::launcher::getWindowDefaults().choosable;
    AppManifest fontSettingsManifest {};
    ctx.hasFontSettings = app_manager_find_manifest("tactility.fontsettings", &fontSettingsManifest) == ERROR_NONE;

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.selectColorBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.colorResultBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.applyBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.fontsBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.systemBarsBit) == ERROR_NONE);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    // Without a window the app has no way to close, so it ends
    bool should_close = window_manager_open(ctx.appInstanceId, &event_group, &ctx.window, nullptr) != ERROR_NONE;
    while (!should_close) {
        uint32_t flags = 0;
        task_event_group_wait_any(&event_group, &flags, portMAX_DELAY);

        if (flags & ctx.selectColorBit) {
            startColorSelection(&ctx);
        }
        if (flags & ctx.colorResultBit) {
            onColorSelectionResult(&ctx);
        }
        if (flags & ctx.systemBarsBit) {
            applySystemBars(&ctx);
        }
        if (flags & ctx.applyBit) {
            startApply(&ctx);
        }
        if ((flags & ctx.fontsBit) && !ctx.applying) {
            // Its result tells that the font settings may have changed
            AppStartContext context {};
            bool started = false;
            if (app_start_context_from_id("tactility.fontsettings", &context) == ERROR_NONE) {
                app_start_context_set_parent(&context, ctx.appInstanceId);
                AppInstanceId fontsInstanceId = 0;
                started = app_start_with_context(&context, &fontsInstanceId) == ERROR_NONE;
            }
            if (!started) {
                LOG_E(TAG, "Failed to start the Fonts app");
                const char* buttons[] = { tr("OK") };
                window_manager_alert_dialog(ctx.appInstanceId, tr("Appearance"), tr("The Fonts app could not be opened."), buttons, 1, nullptr, nullptr);
            }
        }

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                should_close = true;
            } else if (event.type == APP_EVENT_RESULT) {
                app_manager_stop(event.result.launch_id);
                // The Fonts app saved the font settings
                const auto saved = settings::appearance::loadOrGetDefault();
                lvgl_lock();
                for (auto* settings : { &ctx.savedSettings, &ctx.pendingSettings }) {
                    settings->fontSize = saved.fontSize;
                    settings->regularFontPath = saved.regularFontPath;
                    settings->monoFontPath = saved.monoFontPath;
                }
                lvgl_unlock();
            }
        }

        if (!should_close) {
            showWindow(&ctx);
        }
    }

    window_manager_close(ctx.window);
    // A chip can be pressed right before closing
    if (ctx.pendingSystemBars != ctx.savedSystemBars) {
        applySystemBars(&ctx);
    }
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);
    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.appearance",
    .name = "Appearance",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_SINGLE_INSTANCE,
    .stack = {}
};

} // namespace tt::app::appearancesettings
