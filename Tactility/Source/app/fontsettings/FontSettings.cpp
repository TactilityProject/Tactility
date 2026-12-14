#define L10N_APP "fontsettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/file/File.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/lvgl/FontCache.h>
#include <Tactility/lvgl/FontFiles.h>
#include <Tactility/lvgl/FontSizes.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/lvgl/Lvgl.h>
#include <Tactility/settings/AppearanceSettings.h>
#include <Tactility/settings/Language.h>

#include <app/event.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/dialog.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/Allocator.hpp>
#include <tactility/check.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/log.h>

#include <lvgl.h>
#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/spinner.h>
#include <lvgl/widgets/toolbar.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace tt::app::fontsettings {

constexpr auto* TAG = "FontSettings";

extern const ::AppManifest manifest;

namespace {

constexpr uint16_t MIN_FONT_SIZE = 10;
constexpr uint16_t MAX_FONT_SIZE = 32;
/** Downloading and generating fonts need more stack than the app task has */
constexpr size_t WORKER_STACK_SIZE = 8192;

enum class FontSlot {
    Regular,
    Mono
};

enum class Job {
    Apply,
    Download,
    Delete,
};

/** A file that can be downloaded: a system TTF or a language pack */
struct Download {
    /** The system TTF, or nullptr for a language pack */
    const RemoteAsset* asset = nullptr;
    /** The language of the pack */
    settings::Language language = settings::Language::en_US;
    std::string title;
    std::string sizeText;
    bool downloaded = false;
    /** The loaded fonts use it, so it can't be deleted */
    bool inUse = false;
};

struct FontRowWidgets {
    lv_obj_t* defaultButton = nullptr;
    lv_obj_t* fileLabel = nullptr;
    lv_obj_t* warningLabel = nullptr;
};

struct DownloadRowWidgets {
    lv_obj_t* sizeLabel = nullptr;
    lv_obj_t* button = nullptr;
    lv_obj_t* icon = nullptr;
    lv_obj_t* spinner = nullptr;
};

struct Context {
    uint32_t appInstanceId = 0;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t selectRegularBit = 0;
    uint32_t selectMonoBit = 0;
    uint32_t fileResultBit = 0;
    uint32_t applyBit = 0;
    uint32_t downloadBit = 0;
    uint32_t workerDoneBit = 0;
    uint32_t cancelBit = 0;

    settings::appearance::AppearanceSettings savedSettings;
    /** Accessed with the LVGL lock held */
    settings::appearance::AppearanceSettings pendingSettings;
    /** Characters in the pending font files, accessed with the LVGL lock held */
    size_t regularCharacterCount = 0;
    size_t monoCharacterCount = 0;
    /** Accessed with the LVGL lock held */
    bool applyFailed = false;
    /** The system TTFs that fonts of another size need, read by the app task */
    bool systemFontsDownloaded = false;
    /** Accessed with the LVGL lock held */
    std::vector<Download> downloads;
    /** The index in downloads of the item that is downloaded or deleted, or -1. Accessed with the LVGL lock held. */
    int32_t busyDownload = -1;
    /** The index in downloads of the pressed button */
    std::atomic<int32_t> pressedDownload = -1;

    Thread* worker = nullptr;
    /** Whether the worker runs, read by the widgets */
    std::atomic<bool> working = false;
    /** Set before the worker starts, read after it's joined */
    std::atomic<Job> job = Job::Apply;
    lvgl::FontConfiguration applyConfiguration;
    /** The settings that applyConfiguration was made from, which are saved when it's applied */
    settings::appearance::AppearanceSettings applySettings;
    bool workerSucceeded = false;
    error_t workerError = ERROR_NONE;

    /** Signaled by the file dialog, which stores the path or an empty one in selectedPath first */
    std::basic_string<char, std::char_traits<char>, tt::OptExternalAllocator<char>> selectedPath;
    bool filePending = false;
    FontSlot selectSlot = FontSlot::Regular;

    int32_t contentScrollY = 0;

    // Valid while the window is shown
    lv_obj_t* content = nullptr;
    lv_obj_t* applyButton = nullptr;
    lv_obj_t* spinner = nullptr;
    lv_obj_t* sizeRow = nullptr;
    lv_obj_t* sizeHintLabel = nullptr;
    FontRowWidgets regularRow;
    FontRowWidgets monoRow;
    lv_obj_t* errorLabel = nullptr;
    std::vector<DownloadRowWidgets> downloadRows;
};

lvgl::FontConfiguration toFontConfiguration(const settings::appearance::AppearanceSettings& settings) {
    // The font of the language follows the language setting
    auto configuration = lvgl::getFontConfiguration();
    configuration.defaultSize = settings.fontSize != 0 ? settings.fontSize : lvgl::getDefaultFontSize();
    configuration.regularFontPath = settings.regularFontPath;
    configuration.monoFontPath = settings.monoFontPath;
    return configuration;
}

std::string& getFontPath(settings::appearance::AppearanceSettings& settings, FontSlot slot) {
    return slot == FontSlot::Regular ? settings.regularFontPath : settings.monoFontPath;
}

size_t& getCharacterCount(Context* ctx, FontSlot slot) {
    return slot == FontSlot::Regular ? ctx->regularCharacterCount : ctx->monoCharacterCount;
}

size_t getCharacterCount(const std::string& path) {
    return path.empty() ? 0 : lvgl::getTtfCharacterCount(path);
}

std::string formatSize(size_t bytes) {
    char text[24];
    if (bytes >= 1024 * 1024) {
        snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        snprintf(text, sizeof(text), "%u kB", static_cast<unsigned>((bytes + 1023) / 1024));
    }
    return text;
}

/** The file name without its CRC32 and extension, e.g. "AdwaitaSans" */
std::string getTitle(const RemoteAsset& asset) {
    std::string name = file::getLastPathSegment(asset.path);
    const auto dot = name.find_last_of('.');
    return dot == std::string::npos ? name : name.substr(0, dot);
}

/** Reads the state of the downloads. Reads files, so it runs on the app task. */
std::vector<Download> loadDownloads() {
    const auto active = lvgl::getFontConfiguration();
    const bool otherSize = active.defaultSize != lvgl::getDefaultFontSize();
    std::vector<Download> downloads;
    for (size_t i = 0; i < lvgl::getSystemFontFileCount(); i++) {
        const auto& asset = lvgl::getSystemFontFile(i);
        Download download;
        download.asset = &asset;
        download.title = getTitle(asset);
        download.sizeText = formatSize(asset.size);
        download.downloaded = lvgl::isSystemFontFileDownloaded(asset);
        download.inUse = download.downloaded && otherSize;
        downloads.push_back(download);
    }
#ifdef TT_LANGUAGE_PACKS
    const auto language = settings::getLanguage();
    size_t count = 0;
    const auto* packs = i18n::getPackLanguages(count);
    for (size_t i = 0; i < count; i++) {
        if (!settings::isLanguageAvailable(packs[i].language, false)) {
            continue;
        }
        Download download;
        download.language = packs[i].language;
        lvgl_lock();
        download.title = lvgl::getLanguageName(packs[i].language);
        lvgl_unlock();
        i18n::LanguagePackInfo info;
        if (!i18n::getLanguagePackInfo(packs[i].locale, info)) {
            continue;
        }
        download.downloaded = i18n::isLanguagePackInstalled(packs[i].locale);
        // The size of a pack is in its description on the CDN, which is only downloaded with the pack
        i18n::LanguagePackDownload packDownload;
        download.sizeText = i18n::getLanguagePackDownload(packs[i].locale, packDownload) ? formatSize(packDownload.size) : tr("Language pack");
        download.inUse = download.downloaded && language == packs[i].language;
        downloads.push_back(download);
    }
#endif
    return downloads;
}

// region Widgets

void updateFontRow(const FontRowWidgets& row, const std::string& path, size_t characterCount) {
    lv_label_set_text(row.fileLabel, path.empty() ? tr("System font") : file::getLastPathSegment(path).c_str());
    lv_obj_set_hidden(row.defaultButton, path.empty());
    const bool large = !path.empty() && characterCount > lvgl::LARGE_FONT_CHARACTER_COUNT;
    if (large) {
        lv_label_set_text(row.warningLabel, i18n::format(tr("Contains {} characters: creating the fonts can take long and use a lot of memory."), { std::to_string(characterCount) }).c_str());
    }
    lv_obj_set_hidden(row.warningLabel, !large);
}

void updateDownloadRows(Context* ctx) {
    for (size_t i = 0; i < ctx->downloadRows.size() && i < ctx->downloads.size(); i++) {
        const auto& download = ctx->downloads[i];
        const auto& row = ctx->downloadRows[i];
        const bool busy = ctx->busyDownload == static_cast<int32_t>(i);
        lv_label_set_text(row.sizeLabel, download.inUse ? tr("In use") : download.sizeText.c_str());
        lv_label_set_text(row.icon, download.downloaded ? LVGL_ICON_SHARED_DELETE : LVGL_ICON_SHARED_DOWNLOAD);
        lv_obj_set_hidden(row.button, busy || download.inUse);
        lv_obj_set_hidden(row.spinner, !busy);
    }
}

/** Updates the widgets to the pending settings. Requires the LVGL lock. */
void updateWidgets(Context* ctx) {
    if (ctx->applyButton == nullptr) {
        return;
    }
    const bool working = ctx->working;
    lv_obj_set_hidden(ctx->applyButton, working || ctx->pendingSettings == ctx->savedSettings);
    lv_obj_set_hidden(ctx->spinner, !(working && ctx->job == Job::Apply));
    // The fonts of another size are made from the system TTFs
    lv_obj_set_hidden(ctx->sizeHintLabel, ctx->systemFontsDownloaded);
    if (ctx->systemFontsDownloaded) {
        lv_obj_remove_state(ctx->sizeRow, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(ctx->sizeRow, LV_STATE_DISABLED);
    }
    updateFontRow(ctx->regularRow, ctx->pendingSettings.regularFontPath, ctx->regularCharacterCount);
    updateFontRow(ctx->monoRow, ctx->pendingSettings.monoFontPath, ctx->monoCharacterCount);
    lv_obj_set_hidden(ctx->errorLabel, !ctx->applyFailed);
    updateDownloadRows(ctx);
}

void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

void onApplyPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->applyBit);
}

void onFontSizeChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* spinbox = static_cast<lv_obj_t*>(lv_event_get_target(event));
    const auto size = static_cast<uint16_t>(lv_spinbox_get_value(spinbox));
    // The device's default size is stored as "unset", so it follows the device default
    ctx->pendingSettings.fontSize = size == lvgl::getDefaultFontSize() ? 0 : size;
    updateWidgets(ctx);
}

void onFontSizeDecrementPressed(lv_event_t* event) {
    lv_spinbox_decrement(static_cast<lv_obj_t*>(lv_event_get_user_data(event)));
}

void onFontSizeIncrementPressed(lv_event_t* event) {
    lv_spinbox_increment(static_cast<lv_obj_t*>(lv_event_get_user_data(event)));
}

void onSelectRegularPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->selectRegularBit);
}

void onSelectMonoPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->selectMonoBit);
}

void onDefaultRegularPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingSettings.regularFontPath.clear();
    ctx->regularCharacterCount = 0;
    updateWidgets(ctx);
}

void onDefaultMonoPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingSettings.monoFontPath.clear();
    ctx->monoCharacterCount = 0;
    updateWidgets(ctx);
}

void onDownloadPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* button = static_cast<lv_obj_t*>(lv_event_get_current_target(event));
    ctx->pressedDownload = static_cast<int32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(button)));
    task_event_group_signal(ctx->eventGroup, ctx->downloadBit);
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

lv_obj_t* createButton(lv_obj_t* parent, const char* text, lv_event_cb_t callback, Context* ctx) {
    auto* button = lv_button_create(parent);
    auto* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_add_event_cb(button, callback, LV_EVENT_SHORT_CLICKED, ctx);
    return button;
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

/** A label above a smaller label, which take the width that the other items of the row leave. Texts that don't fit scroll. */
lv_obj_t* createTexts(lv_obj_t* row, const char* title, lv_obj_t** subtitle) {
    auto* texts = lv_obj_create(row);
    lv_obj_remove_style_all(texts);
    lv_obj_set_height(texts, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(texts, 1);
    lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollable(texts, false);

    auto* label = lv_label_create(texts);
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_text(label, title);

    *subtitle = lv_label_create(texts);
    lv_obj_set_width(*subtitle, LV_PCT(100));
    lv_label_set_long_mode(*subtitle, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(*subtitle, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
    return texts;
}

FontRowWidgets createFontRow(lv_obj_t* parent, const char* title, lv_event_cb_t onSelect, lv_event_cb_t onDefault, Context* ctx) {
    FontRowWidgets widgets;
    // "Title                [Default] [Select]"
    // "file.ttf"
    auto* row = createRow(parent);
    createTexts(row, title, &widgets.fileLabel);
    widgets.defaultButton = createButton(row, tr("Default"), onDefault, ctx);
    createButton(row, tr("Select"), onSelect, ctx);
    lvgl_grid_navigation_add(row);

    widgets.warningLabel = lv_label_create(parent);
    lv_obj_set_width(widgets.warningLabel, LV_PCT(100));
    lv_label_set_long_mode(widgets.warningLabel, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_color(widgets.warningLabel, lv_palette_main(LV_PALETTE_ORANGE), LV_STATE_DEFAULT);
    return widgets;
}

DownloadRowWidgets createDownloadRow(lv_obj_t* parent, const Download& download, size_t index, Context* ctx) {
    DownloadRowWidgets widgets;
    // "Title           [icon]"
    // "size"
    auto* row = createRow(parent);
    createTexts(row, download.title.c_str(), &widgets.sizeLabel);

    widgets.button = lvgl_icon_button_create(row);
    lv_obj_set_user_data(widgets.button, reinterpret_cast<void*>(static_cast<uintptr_t>(index)));
    lv_obj_add_event_cb(widgets.button, onDownloadPressed, LV_EVENT_SHORT_CLICKED, ctx);
    widgets.icon = lv_label_create(widgets.button);
    lv_obj_set_style_text_font(widgets.icon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);

    widgets.spinner = lvgl_spinner_create(row);
    lvgl_grid_navigation_add(row);
    return widgets;
}

void createSizeCard(lv_obj_t* parent, Context* ctx) {
    auto* card = createSection(parent, tr("Font size"));
    ctx->sizeRow = createRow(card);
    auto* font_size_label = lv_label_create(ctx->sizeRow);
    lv_label_set_text(font_size_label, tr("Font size"));
    lv_obj_set_flex_grow(font_size_label, 1);
    // [-] [size] [+]
    auto* font_size_spinbox = lv_spinbox_create(ctx->sizeRow);
    lv_spinbox_set_range(font_size_spinbox, MIN_FONT_SIZE, MAX_FONT_SIZE);
    lv_spinbox_set_digit_format(font_size_spinbox, 2, 0);
    lv_spinbox_set_step(font_size_spinbox, 1);
    // Wide enough for the digits and the room that the text field keeps for its cursor, so it never scrolls the digits out of view.
    // The size is set before the value, because setting the value scrolls to the cursor using the current size.
    const lv_font_t* font_size_font = lv_obj_get_style_text_font(font_size_spinbox, LV_PART_MAIN);
    lv_point_t digits_size;
    lv_text_get_size(&digits_size, "00", font_size_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int32_t font_size_content_width = digits_size.x + lv_font_get_line_height(font_size_font);
    lv_obj_set_width(font_size_spinbox, font_size_content_width +
        lv_obj_get_style_pad_left(font_size_spinbox, LV_PART_MAIN) + lv_obj_get_style_pad_right(font_size_spinbox, LV_PART_MAIN) +
        2 * lv_obj_get_style_border_width(font_size_spinbox, LV_PART_MAIN));
    lv_obj_set_style_text_align(font_size_spinbox, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    const uint16_t font_size = ctx->pendingSettings.fontSize != 0 ? ctx->pendingSettings.fontSize : lvgl::getDefaultFontSize();
    lv_spinbox_set_value(font_size_spinbox, font_size);
    // The value is changed with the buttons, so the digit cursor isn't shown: no background, and the digit in the text colour
    lv_obj_set_style_bg_opa(font_size_spinbox, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_set_style_text_color(font_size_spinbox, lv_obj_get_style_text_color(font_size_spinbox, LV_PART_MAIN), LV_PART_CURSOR);
    lv_obj_add_event_cb(font_size_spinbox, onFontSizeChanged, LV_EVENT_VALUE_CHANGED, ctx);
    auto* decrement_button = createStepButton(ctx->sizeRow, LV_SYMBOL_MINUS, onFontSizeDecrementPressed, font_size_spinbox);
    lv_obj_move_to_index(decrement_button, lv_obj_get_index(font_size_spinbox));
    createStepButton(ctx->sizeRow, LV_SYMBOL_PLUS, onFontSizeIncrementPressed, font_size_spinbox);
    lvgl_grid_navigation_add(ctx->sizeRow);

    ctx->sizeHintLabel = lv_label_create(card);
    lv_obj_set_width(ctx->sizeHintLabel, LV_PCT(100));
    lv_label_set_long_mode(ctx->sizeHintLabel, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(ctx->sizeHintLabel, tr("Download the system fonts below to change the font size."));
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, tr("Fonts"));
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onBackPressed, ctx);
    ctx->spinner = lvgl_toolbar_add_spinner_action(toolbar);
    ctx->applyButton = lvgl_toolbar_add_image_button_action(toolbar, LV_SYMBOL_OK, onApplyPressed, ctx);

    auto* content = lv_obj_create(parent);
    ctx->content = content;
    lv_obj_set_width(content, LV_PCT(100));
    lv_obj_set_flex_grow(content, 1);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_border_width(content, 0, LV_STATE_DEFAULT);

    createSizeCard(content, ctx);

    auto* custom_card = createSection(content, tr("Custom fonts"));
    ctx->regularRow = createFontRow(custom_card, tr("Regular font"), onSelectRegularPressed, onDefaultRegularPressed, ctx);
    ctx->monoRow = createFontRow(custom_card, tr("Monospace font"), onSelectMonoPressed, onDefaultMonoPressed, ctx);
    ctx->errorLabel = lv_label_create(custom_card);
    lv_obj_set_width(ctx->errorLabel, LV_PCT(100));
    lv_label_set_long_mode(ctx->errorLabel, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(ctx->errorLabel, tr("Failed to create the fonts. Check that the selected files are TrueType fonts."));
    lv_obj_set_style_text_color(ctx->errorLabel, lv_palette_main(LV_PALETTE_RED), LV_STATE_DEFAULT);

    auto* downloads_card = createSection(content, tr("Downloads"));
    ctx->downloadRows.clear();
    for (size_t i = 0; i < ctx->downloads.size(); i++) {
        ctx->downloadRows.push_back(createDownloadRow(downloads_card, ctx->downloads[i], i, ctx));
    }

    updateWidgets(ctx);

    // The window is rebuilt when it's shown again, e.g. after a dialog
    lv_obj_update_layout(content);
    lv_obj_scroll_to_y(content, ctx->contentScrollY, LV_ANIM_OFF);
}

void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    // The LVGL lock is already held, so the content can still be read
    ctx->contentScrollY = lv_obj_get_scroll_y(ctx->content);
    ctx->content = nullptr;
    ctx->applyButton = nullptr;
    ctx->spinner = nullptr;
    ctx->sizeRow = nullptr;
    ctx->sizeHintLabel = nullptr;
    ctx->regularRow = {};
    ctx->monoRow = {};
    ctx->errorLabel = nullptr;
    ctx->downloadRows.clear();
}

// endregion

// region Work

void showError(Context* ctx, const char* message) {
    const char* buttons[] = { tr("OK") };
    window_manager_alert_dialog(ctx->appInstanceId, tr("Fonts"), message, buttons, 1, nullptr, nullptr);
}

/** Reads the state of the downloads and shows it */
void refreshDownloads(Context* ctx) {
    auto downloads = loadDownloads();
    const bool systemFontsDownloaded = lvgl::areSystemFontFilesAvailable();
    lvgl_lock();
    // The same files as when the rows were made, with their new state
    ctx->downloads = std::move(downloads);
    ctx->systemFontsDownloaded = systemFontsDownloaded;
    updateWidgets(ctx);
    lvgl_unlock();
}

int32_t workerMain(void* context) {
    auto* ctx = static_cast<Context*>(context);
    ctx->workerError = ERROR_NONE;
    switch (ctx->job) {
        case Job::Apply:
            ctx->workerSucceeded = lvgl::updateFontCache(ctx->applyConfiguration);
            break;
        case Job::Download: {
            lvgl_lock();
            const Download download = ctx->downloads[ctx->busyDownload];
            lvgl_unlock();
            if (download.asset != nullptr) {
                ctx->workerError = lvgl::downloadSystemFontFile(*download.asset, ctx->eventGroup, ctx->cancelBit);
            } else {
#ifdef TT_LANGUAGE_PACKS
                ctx->workerError = i18n::installLanguagePack(i18n::getLanguagePackLocale(download.language), ctx->eventGroup, ctx->cancelBit);
#endif
            }
            ctx->workerSucceeded = ctx->workerError == ERROR_NONE;
            break;
        }
        case Job::Delete: {
            lvgl_lock();
            const Download download = ctx->downloads[ctx->busyDownload];
            lvgl_unlock();
            if (download.asset != nullptr) {
                ctx->workerSucceeded = lvgl::deleteSystemFontFile(*download.asset);
            } else {
#ifdef TT_LANGUAGE_PACKS
                ctx->workerSucceeded = i18n::deleteLanguagePack(i18n::getLanguagePackLocale(download.language));
#endif
            }
            break;
        }
    }
    task_event_group_signal(ctx->eventGroup, ctx->workerDoneBit);
    return 0;
}

bool startWorker(Context* ctx, Job job) {
    ctx->job = job;
    ctx->workerSucceeded = false;
    ctx->worker = thread_alloc();
    if (ctx->worker == nullptr) {
        LOG_E(TAG, "Failed to create thread");
        return false;
    }
    thread_set_name(ctx->worker, "font_settings");
    thread_set_stack_size(ctx->worker, WORKER_STACK_SIZE);
    thread_set_main_function(ctx->worker, workerMain, ctx);
    ctx->working = true;
    if (thread_start(ctx->worker) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start thread");
        thread_free(ctx->worker);
        ctx->worker = nullptr;
        ctx->working = false;
        return false;
    }
    return true;
}

void joinWorker(Context* ctx) {
    if (ctx->worker != nullptr) {
        thread_join(ctx->worker, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(ctx->worker);
        ctx->worker = nullptr;
        ctx->working = false;
    }
}

void startApply(Context* ctx) {
    if (ctx->worker != nullptr) {
        return;
    }
    lvgl_lock();
    ctx->applyConfiguration = toFontConfiguration(ctx->pendingSettings);
    ctx->applySettings = ctx->pendingSettings;
    ctx->applyFailed = false;
    lvgl_unlock();
    if (ctx->applyConfiguration.defaultSize != lvgl::getDefaultFontSize() && !ctx->systemFontsDownloaded) {
        showError(ctx, tr("Download the system fonts below to change the font size."));
        return;
    }
    if (!startWorker(ctx, Job::Apply)) {
        showError(ctx, tr("The task could not be started. Try again."));
    }
    lvgl_lock();
    updateWidgets(ctx);
    lvgl_unlock();
}

void finishApply(Context* ctx) {
    if (!ctx->workerSucceeded) {
        LOG_E(TAG, "Failed to update the font cache");
        lvgl_lock();
        ctx->applyFailed = true;
        updateWidgets(ctx);
        lvgl_unlock();
        return;
    }
    // Other apps change the other appearance settings
    auto settings = settings::appearance::loadOrGetDefault();
    // The settings of the fonts that are loaded, not the edits made while they were prepared
    lvgl_lock();
    settings.fontSize = ctx->applySettings.fontSize;
    settings.regularFontPath = ctx->applySettings.regularFontPath;
    settings.monoFontPath = ctx->applySettings.monoFontPath;
    lvgl_unlock();
    if (!settings::appearance::save(settings)) {
        // Fonts that aren't saved would revert on the next boot: keep the changes pending for a retry
        LOG_E(TAG, "Failed to save settings");
        lvgl_lock();
        updateWidgets(ctx);
        lvgl_unlock();
        return;
    }
    lvgl_lock();
    ctx->savedSettings = settings;
    // Edits made while the fonts were prepared stay pending
    auto pending = settings;
    pending.fontSize = ctx->pendingSettings.fontSize;
    pending.regularFontPath = ctx->pendingSettings.regularFontPath;
    pending.monoFontPath = ctx->pendingSettings.monoFontPath;
    ctx->pendingSettings = pending;
    lvgl_unlock();

    // The window is rebuilt from the saved settings when LVGL starts again
    LOG_I(TAG, "Restarting LVGL with the new fonts");
    lvgl::stop();
    lvgl::loadFonts(ctx->applyConfiguration);
    lvgl::start();
    refreshDownloads(ctx);
}

void onDownloadButton(Context* ctx) {
    const int32_t index = ctx->pressedDownload.exchange(-1);
    if (ctx->worker != nullptr) {
        return;
    }
    lvgl_lock();
    const bool valid = index >= 0 && index < static_cast<int32_t>(ctx->downloads.size()) && !ctx->downloads[index].inUse;
    const bool downloaded = valid && ctx->downloads[index].downloaded;
    if (valid) {
        ctx->busyDownload = index;
    }
    lvgl_unlock();
    if (!valid) {
        return;
    }
    if (!startWorker(ctx, downloaded ? Job::Delete : Job::Download)) {
        lvgl_lock();
        ctx->busyDownload = -1;
        lvgl_unlock();
        showError(ctx, tr("The task could not be started. Try again."));
    }
    lvgl_lock();
    updateWidgets(ctx);
    lvgl_unlock();
}

void onWorkerDone(Context* ctx) {
    joinWorker(ctx);
    if (ctx->job == Job::Apply) {
        finishApply(ctx);
        return;
    }
    lvgl_lock();
    ctx->busyDownload = -1;
    lvgl_unlock();
    refreshDownloads(ctx);
    if (ctx->workerSucceeded || ctx->workerError == ERROR_INVALID_STATE) {
        return;
    }
    if (ctx->job == Job::Delete) {
        showError(ctx, tr("The file could not be deleted."));
    } else if (ctx->workerError == ERROR_NOT_SUPPORTED) {
        showError(ctx, tr("The downloaded file is damaged."));
    } else {
        showError(ctx, tr("The file could not be downloaded."));
    }
}

void startFileSelection(Context* ctx, FontSlot slot) {
    if (ctx->filePending || ctx->worker != nullptr) {
        return;
    }
    ctx->filePending = true;
    ctx->selectSlot = slot;
    const error_t error = window_manager_file_dialog(ctx->appInstanceId, nullptr, [](const char* const* paths, uint32_t path_count, void* userData) {
        auto* ctx = static_cast<Context*>(userData);
        ctx->selectedPath = path_count > 0 ? paths[0] : "";
        task_event_group_signal(ctx->eventGroup, ctx->fileResultBit);
    }, ctx);
    if (error != ERROR_NONE) {
        ctx->filePending = false;
    }
}

void onFileSelectionResult(Context* ctx) {
    const std::string selected_path = ctx->selectedPath.c_str();
    ctx->filePending = false;
    if (selected_path.empty()) {
        return;
    }
    const size_t character_count = getCharacterCount(selected_path);
    lvgl_lock();
    getFontPath(ctx->pendingSettings, ctx->selectSlot) = selected_path;
    getCharacterCount(ctx, ctx->selectSlot) = character_count;
    updateWidgets(ctx);
    lvgl_unlock();
}

// endregion

int32_t appMain(int argc, char* argv[]) {
    Context ctx;
    ctx.appInstanceId = app_scheduler_current_app_id();
    ctx.savedSettings = settings::appearance::loadOrGetDefault();
    ctx.pendingSettings = ctx.savedSettings;
    ctx.regularCharacterCount = getCharacterCount(ctx.pendingSettings.regularFontPath);
    ctx.monoCharacterCount = getCharacterCount(ctx.pendingSettings.monoFontPath);
    ctx.downloads = loadDownloads();
    ctx.systemFontsDownloaded = lvgl::areSystemFontFilesAvailable();

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.selectRegularBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.selectMonoBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.fileResultBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.applyBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.downloadBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.workerDoneBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.cancelBit) == ERROR_NONE);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = window_manager_create_ext(ctx.appInstanceId, createWidgets, destroyWidgets, &ctx);

    const uint32_t waitBits = ctx.selectRegularBit | ctx.selectMonoBit | ctx.fileResultBit | ctx.applyBit | ctx.downloadBit | ctx.workerDoneBit | sub.bit;
    bool should_close = false;
    while (!should_close) {
        uint32_t flags = 0;
        task_event_group_wait(&event_group, waitBits, false, &flags, portMAX_DELAY);

        if (flags & ctx.selectRegularBit) {
            startFileSelection(&ctx, FontSlot::Regular);
        }
        if (flags & ctx.selectMonoBit) {
            startFileSelection(&ctx, FontSlot::Mono);
        }
        if (flags & ctx.fileResultBit) {
            onFileSelectionResult(&ctx);
        }
        if (flags & ctx.applyBit) {
            startApply(&ctx);
        }
        if (flags & ctx.downloadBit) {
            onDownloadButton(&ctx);
        }
        if (flags & ctx.workerDoneBit) {
            onWorkerDone(&ctx);
        }

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                should_close = true;
            }
        }
    }

    // A download stops, font generation finishes first. The worker uses the context.
    task_event_group_signal(&event_group, ctx.cancelBit);
    joinWorker(&ctx);

    window_manager_remove(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);
    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.fontsettings",
    .name = "Fonts",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    // Opened from the Appearance settings
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace tt::app::fontsettings
