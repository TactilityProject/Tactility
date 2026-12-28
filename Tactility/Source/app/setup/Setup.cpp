#include <Tactility/app/setup/Setup.h>

#include <Tactility/i18n/AppTranslations.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/i18n/LanguageSwitch.h>
#include <Tactility/i18n/Localisation.h>
#include <Tactility/lvgl/FontCache.h>
#include <Tactility/lvgl/FontSizes.h>
#include <Tactility/lvgl/Fonts.h>
#include <lvgl_window_manager/system_bars.h>
#include <Tactility/settings/Language.h>
#include <Tactility/settings/SystemSettings.h>
#include <Tactility/settings/Time.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <gps/gps.h>
#include <location/location.h>
#include <mesh/mesh.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <lvgl/devices/indev.h>
#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/spinner.h>
#include <lvgl/widgets/step_indicator.h>
#include <lvgl/widgets/text_button.h>
#include <lvgl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>

// Included last, as it makes std:: resolve to tt::std
#include <Tactility/app/setup/SetupPrivate.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

namespace tt::app::setup {

extern const ::AppManifest manifest;

constexpr auto* TAG = "setup";

namespace {

const char* getMeshBackendLabel(const char* id) {
    const ::std::string_view name = id;
    if (name == "meshcore") return "MeshCore";
    if (name == "meshtastic") return "Meshtastic";
    return id;
}

/** Mesh needs a LoRa radio, and on ESP32 enough memory, which means PSRAM */
bool isMeshSupported() {
#ifdef ESP_PLATFORM
    if (memory_external_total() == 0) {
        return false;
    }
#endif
    for (size_t i = 0; i < mesh_get_radio_count(); i++) {
        MeshRadioKind kind;
        if (mesh_get_radio_kind(i, &kind) == ERROR_NONE && kind == MESH_RADIO_LORA) {
            return mesh_get_backend_count() > 0;
        }
    }
    return false;
}

/** Runs @a action on the app's task, for work that blocks or does file operations */
void runOnAppTask(Context* ctx, ::std::function<void()> action) {
    lvgl_lock();
    ctx->taskActions.push_back(::std::move(action));
    lvgl_unlock();
    task_event_group_signal(ctx->eventGroup, ctx->taskActionBit);
}

void processTaskActions(Context* ctx) {
    lvgl_lock();
    auto actions = ::std::move(ctx->taskActions);
    ctx->taskActions.clear();
    lvgl_unlock();
    for (auto& action : actions) {
        action();
    }
}

void advanceTo(Context* ctx, size_t index) {
    if (index < ctx->steps.size()) {
        ctx->stepIndex = index;
        ctx->phase = Phase::StepIntro;
    } else {
        ctx->phase = Phase::Done;
    }

    lvgl_lock();
    if (ctx->phase == Phase::StepIntro) {
        auto& step = ctx->steps[ctx->stepIndex];
        if (step.choice < 0 && step.defaultChoice) {
            step.choice = step.defaultChoice();
        }
    }
    // Without widgets, createWidgets() renders the current page when the window is shown
    if (ctx->titleLabel != nullptr) {
        renderCurrent(ctx);
    }
    lvgl_unlock();
}

/** Shows the page that a step ends on, so that going back from the next step shows the state it was left in */
void showEndOfStep(Context* ctx, size_t index) {
    auto& step = ctx->steps[index];
    if (step.showLast) {
        ctx->stepIndex = index;
        step.showLast();
    } else if (!step.choiceTitle.empty()) {
        ctx->stepIndex = index;
        ctx->phase = Phase::StepChoice;
        lvgl_lock();
        renderCurrent(ctx);
        lvgl_unlock();
    } else {
        advanceTo(ctx, index);
    }
}

/** Shows the question of the language pack step again instead of its error, e.g. after the Wi-Fi was changed. Runs on the LVGL thread. */
void clearPackError(Context* ctx) {
    lvgl_lock();
    const bool hadError = !ctx->busy && !ctx->packStatus.empty();
    if (hadError) {
        ctx->packStatus.clear();
    }
    lvgl_unlock();
    if (hadError) {
        ctx->rebuildSteps();
    }
}

void onBackClicked(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    // The work of a step runs, e.g. the install of a language pack
    if (ctx->busy) {
        return;
    }
    clearPackError(ctx);
    switch (ctx->phase) {
        case Phase::Language:
            break;
        case Phase::Welcome:
            if (isStepShown(ctx, "language")) {
                ctx->phase = Phase::Language;
                lvgl_lock();
                renderCurrent(ctx);
                lvgl_unlock();
            }
            break;
        case Phase::StepChoice:
        case Phase::WifiSetup:
            advanceTo(ctx, ctx->stepIndex);
            break;
        case Phase::StepIntro:
            if (ctx->stepIndex == 0) {
                ctx->phase = Phase::Welcome;
                lvgl_lock();
                renderCurrent(ctx);
                lvgl_unlock();
            } else {
                showEndOfStep(ctx, ctx->stepIndex - 1);
            }
            break;
        case Phase::Done:
            // An update can leave no configuration steps, e.g. when only the language step changed
            if (ctx->steps.empty()) {
                ctx->phase = Phase::Welcome;
                lvgl_lock();
                renderCurrent(ctx);
                lvgl_unlock();
            } else {
                showEndOfStep(ctx, ctx->steps.size() - 1);
            }
            break;
    }
}

void onSkipClicked(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    // The work of a step runs, e.g. the install of a language pack
    if (ctx->busy) {
        return;
    }
    if (ctx->phase == Phase::StepIntro || ctx->phase == Phase::StepChoice || ctx->phase == Phase::WifiSetup) {
        advanceTo(ctx, ctx->stepIndex + 1);
    }
}

void onContinueClicked(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    // The work of a step runs, e.g. the install of a language pack
    if (ctx->busy) {
        return;
    }
    switch (ctx->phase) {
        case Phase::Language:
            ctx->phase = Phase::Welcome;
            lvgl_lock();
            renderCurrent(ctx);
            lvgl_unlock();
            break;
        case Phase::Welcome:
            advanceTo(ctx, 0);
            break;
        case Phase::StepIntro:
            if (ctx->steps[ctx->stepIndex].choiceTitle.empty()) {
                ctx->steps[ctx->stepIndex].run();
            } else {
                ctx->phase = Phase::StepChoice;
                lvgl_lock();
                renderCurrent(ctx);
                lvgl_unlock();
            }
            break;
        case Phase::StepChoice:
            ctx->steps[ctx->stepIndex].run();
            break;
        case Phase::WifiSetup:
            // With the Wi-Fi that was just set up, a download that failed before can work
            clearPackError(ctx);
            advanceTo(ctx, ctx->stepIndex + 1);
            break;
        case Phase::Done: {
            // Queued after the changes of the steps, so the marker is only saved once they were
            const auto appInstanceId = ctx->appInstanceId;
            runOnAppTask(ctx, [ctx, appInstanceId] {
                // Read here, after a language pick that was queued before this ran
                lvgl_lock();
                const bool languageNotSaved = ctx->pendingPackLanguage >= 0;
                lvgl_unlock();
                // The language of a pack that wasn't installed was only shown in the Setup
                if (languageNotSaved) {
                    localisation_set_locale(settings::toString(settings::getLanguage()).c_str());
                }
                markCompleted();
                app_event_emit_close(appInstanceId);
            });
            break;
        }
    }
}

// Keys enter the button row at Continue, whichever side they came from
static void onButtonRowFocused(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr || lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
        return;
    }
    auto* buttonRow = lv_event_get_current_target_obj(event);
    if (!lv_obj_is_hidden(ctx->continueButton) && !lv_obj_has_state(ctx->continueButton, LV_STATE_DISABLED)) {
        lv_gridnav_set_focused(buttonRow, ctx->continueButton, LV_ANIM_OFF);
    }
}

/** The events and the time zone view check these */
void onWindowDeleted(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    system_bars_set_statusbar_visible(true);
    ctx->content = nullptr;
    ctx->contentInner = nullptr;
    ctx->titleLabel = nullptr;
    ctx->descriptionLabel = nullptr;
    ctx->progressView = nullptr;
    ctx->progressBar = nullptr;
    ctx->backButton = nullptr;
    ctx->skipButton = nullptr;
    ctx->continueButton = nullptr;
    ctx->stepIndicator = nullptr;
    ctx->bottom = nullptr;
    ctx->timeZoneContainer = nullptr;
    ctx->choiceChips = nullptr;
    ctx->wifiContainer = nullptr;
    ctx->timeZoneView->destroyWidgets();
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    system_bars_set_statusbar_visible(false);
    lv_obj_add_event_cb(parent, onWindowDeleted, LV_EVENT_DELETE, ctx);

    ctx->content = lv_obj_create(parent);
    lv_obj_remove_style_all(ctx->content);
    lv_obj_set_size(ctx->content, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_scroll_dir(ctx->content, LV_DIR_VER);
    if (auto* group = lv_group_get_default()) {
        lv_group_add_obj(group, ctx->content);
    }

    // At least as high as the content, so that short pages are centered
    ctx->contentInner = lv_obj_create(ctx->content);
    lv_obj_remove_style_all(ctx->contentInner);
    lv_obj_set_size(ctx->contentInner, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ctx->contentInner, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ctx->contentInner, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->titleLabel = lv_label_create(ctx->contentInner);
    lv_obj_set_width(ctx->titleLabel, LV_PCT(80));
    lv_obj_set_style_text_align(ctx->titleLabel, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ctx->titleLabel, LV_LABEL_LONG_WRAP);
    auto* font = lvgl_get_text_font(getTitleFontSize());
    lv_obj_set_style_text_font(ctx->titleLabel, font, 0);

    ctx->descriptionLabel = lv_label_create(ctx->contentInner);
    lv_obj_set_width(ctx->descriptionLabel, LV_PCT(80));
    lv_obj_set_style_text_align(ctx->descriptionLabel, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ctx->descriptionLabel, LV_LABEL_LONG_WRAP);

    // A language pack is installed or the language is set
    ctx->progressView = lv_obj_create(ctx->contentInner);
    lv_obj_remove_style_all(ctx->progressView);
    lv_obj_set_size(ctx->progressView, LV_PCT(80), LV_SIZE_CONTENT);
    // The progress bar with the spinner at its right, or the spinner alone when the progress isn't known
    lv_obj_set_flex_flow(ctx->progressView, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctx->progressView, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ctx->progressView, LV_DPX(8), LV_STATE_DEFAULT);
    ctx->progressBar = lv_bar_create(ctx->progressView);
    lv_obj_set_flex_grow(ctx->progressBar, 1);
    lv_bar_set_range(ctx->progressBar, 0, 100);
    lvgl_spinner_create(ctx->progressView);
    lv_obj_set_hidden(ctx->progressView, true);

    // The choices of a step: one can be picked, and they wrap to more lines on narrow screens
    ctx->choiceChips = lv_obj_create(ctx->contentInner);
    lv_obj_remove_style_all(ctx->choiceChips);
    lv_obj_set_size(ctx->choiceChips, LV_PCT(100), LV_SIZE_CONTENT);
    // The chip margins space the choices, so they fit on one line on small screens
    lv_obj_set_flex_flow(ctx->choiceChips, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(ctx->choiceChips, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lvgl_grid_navigation_add(ctx->choiceChips);
    lv_obj_set_hidden(ctx->choiceChips, true);

    // Filled with the time zone list on the time zone page
    ctx->timeZoneContainer = lv_obj_create(parent);
    lv_obj_remove_style_all(ctx->timeZoneContainer);
    lv_obj_set_flex_flow(ctx->timeZoneContainer, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(ctx->timeZoneContainer, LV_DPX(8), LV_STATE_DEFAULT);
    lv_obj_set_hidden(ctx->timeZoneContainer, true);

    // Filled with the network list on the Wi-Fi page
    ctx->wifiContainer = lv_obj_create(parent);
    lv_obj_remove_style_all(ctx->wifiContainer);
    lv_obj_set_flex_flow(ctx->wifiContainer, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(ctx->wifiContainer, LV_DPX(8), LV_STATE_DEFAULT);
    lv_obj_set_hidden(ctx->wifiContainer, true);

    // The buttons, with the progress through the pages below them at the bottom
    auto* bottom = lv_obj_create(parent);
    ctx->bottom = bottom;
    lv_obj_remove_style_all(bottom);
    lv_obj_set_size(bottom, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(bottom, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(bottom, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(bottom, LV_ALIGN_BOTTOM_MID, 0, 0);

    // Back on the left, and Skip next to Continue on the right
    auto* buttonRow = lv_obj_create(bottom);
    lv_obj_remove_style_all(buttonRow);
    lv_obj_set_size(buttonRow, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(buttonRow, LV_DPX(8), LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(buttonRow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(buttonRow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->backButton = lvgl_text_button_create(buttonRow);
    lv_label_set_text(lv_label_create(ctx->backButton), tr("Back"));
    lv_obj_add_event_cb(ctx->backButton, onBackClicked, LV_EVENT_SHORT_CLICKED, ctx);

    auto* spacer = lv_obj_create(buttonRow);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_height(spacer, 1);
    lv_obj_set_flex_grow(spacer, 1);
    // Grid navigation would otherwise stop on it
    lv_obj_set_clickable(spacer, false);

    ctx->skipButton = lvgl_text_button_create(buttonRow);
    lv_label_set_text(lv_label_create(ctx->skipButton), tr("Skip"));
    lv_obj_add_event_cb(ctx->skipButton, onSkipClicked, LV_EVENT_SHORT_CLICKED, ctx);

    ctx->continueButton = lv_button_create(buttonRow);
    lv_label_set_text(lv_label_create(ctx->continueButton), tr("Continue"));
    lv_obj_add_event_cb(ctx->continueButton, onContinueClicked, LV_EVENT_SHORT_CLICKED, ctx);

    ctx->stepIndicator = lvgl_step_indicator_create(bottom);
    lvgl_step_indicator_set_step_count(ctx->stepIndicator, getStepCount(ctx));

    // The arrow keys move between the buttons, and Continue has the focus first
    lvgl_grid_navigation_add(buttonRow);
    // Added after grid navigation's own handler, so it runs after it
    lv_obj_add_event_cb(buttonRow, onButtonRowFocused, LV_EVENT_FOCUSED, ctx);
    if (!lvgl_indev_exists(LV_INDEV_TYPE_POINTER)) {
        lv_group_focus_obj(buttonRow);
        lv_gridnav_set_focused(buttonRow, ctx->continueButton, LV_ANIM_OFF);
    }

    renderCurrent(ctx);
}

/**
 * Starts an update of the widgets, or builds them when they don't exist yet, which shows the current state.
 * @return true when the caller has to update the widgets and call window_manager_end()
 */
bool beginUpdate(Context* ctx) {
    WindowContent content {};
    if (!window_manager_begin(ctx->window, &content)) {
        return false;
    }
    if (content.is_new) {
        createWidgets(content.root, ctx);
        window_manager_end(ctx->window);
        return false;
    }
    return true;
}

/** Builds the widgets when the window is shown and has none yet */
void buildWindow(Context* ctx) {
    if (beginUpdate(ctx)) {
        window_manager_end(ctx->window);
    }
}

/** Shows the current page again, after the steps were rebuilt. Runs on the app task. */
void renderAgain(Context* ctx) {
    ctx->rebuildSteps();
    if (beginUpdate(ctx)) {
        renderCurrent(ctx);
        window_manager_end(ctx->window);
    }
}

void setPackStatus(Context* ctx, const char* status, bool busy) {
    lvgl_lock();
    ctx->packStatus = status;
    ctx->busy = busy;
    lvgl_unlock();
    renderAgain(ctx);
}

/** The fonts decide how the names of the languages are shown, see lvgl::getLanguageName(). Requires the LVGL lock. */
void updateLanguageNames(Context* ctx) {
    for (size_t i = 0; i < ctx->languageOrder.size(); i++) {
        ctx->languageStep.choices[i] = lvgl::getLanguageName(static_cast<settings::Language>(ctx->languageOrder[i]));
    }
}

/** Sets the language and loads its fonts, which restarts LVGL when they change. Runs on the app task. */
/** @param[in] request the languageRequest of the pick that set it, or 0 when it wasn't picked */
bool applyLanguage(Context* ctx, settings::Language language, uint32_t request = 0) {
    lvgl_lock();
    ctx->busy = true;
    lvgl_unlock();
#ifdef TT_LANGUAGE_PACKS
    if (const char* locale = i18n::getLanguagePackLocale(language)) {
        i18n::loadLanguagePackCatalogs(locale);
    }
#endif
    // The domains read the catalogs of the new locale from the pack when it's set
    const bool switched = i18n::switchLanguage(language);
    const auto current = settings::getLanguage();
    lvgl_lock();
    ctx->activeLanguage = static_cast<int32_t>(current);
    updateLanguageNames(ctx);
    for (size_t i = 0; i < ctx->languageOrder.size(); i++) {
        // A language that was picked after this one keeps its selection
        if (ctx->languageOrder[i] == ctx->activeLanguage && !switched && (request == 0 || request == ctx->languageRequest)) {
            ctx->languageStep.choice = static_cast<int32_t>(i);
        }
    }
    ctx->busy = false;
    lvgl_unlock();
    return switched;
}

#ifdef TT_LANGUAGE_PACKS

/**
 * Shows the Setup in a language whose pack isn't installed, with the catalogs and fonts of the firmware.
 * The language isn't saved: the language pack step after the Wi-Fi step installs the pack and saves it. Runs on the app task.
 */
void showSetupInLanguage(Context* ctx, settings::Language language) {
    const char* locale = i18n::getLanguagePackLocale(language);
    i18n::loadLanguageSetupCatalogs(locale);
    // Adds the Setup catalogs to the domains, which reads no files
    i18n::reopenAppDomains();
    lvgl_lock();
    ctx->pendingPackLanguage = static_cast<int32_t>(language);
    lvgl_unlock();
    localisation_set_locale(locale);
    renderAgain(ctx);
}

std::string formatMegabytes(uint64_t bytes) {
    char text[16];
    snprintf(text, sizeof(text), "%.1f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

/** Downloads and installs the pack, showing the progress. Runs on the app task. @return false when it failed, which is shown */
bool downloadPack(Context* ctx, const char* locale, const i18n::LanguagePackInfo& info) {
    const auto fonts = lvgl::getFontConfiguration();
    const auto sizes = lvgl::getLanguageFontSizes(fonts.defaultSize, info.minFontSize, info.largeFont);
    setPackStatus(ctx, tr("Downloading..."), true);
    // A pack on a storage card needs no description, the size of the archive on the CDN does
    size_t archiveSize = 0;
    if (!i18n::isLanguagePackOnStorage(locale)) {
        i18n::LanguagePackDownload download;
        if (i18n::fetchLanguagePackDownload(locale, ctx->eventGroup, 0) != ERROR_NONE || !i18n::getLanguagePackDownload(locale, download)) {
            setPackStatus(ctx, tr("The language pack could not be downloaded."), false);
            return false;
        }
        archiveSize = download.size;
    }
    uint64_t needed = 0;
    uint64_t available = 0;
    if (!i18n::hasLanguagePackSpace(archiveSize, i18n::estimateLanguagePackFontCacheSize(info.glyphs, sizes, lvgl::getGeneratedFontBpp()), needed, available)) {
        setPackStatus(ctx, i18n::format(tr("Not enough storage: {} MB is needed and {} MB is free."), { formatMegabytes(needed), formatMegabytes(available) }).c_str(), false);
        return false;
    }
    lvgl_lock();
    ctx->packProgress = 0;
    lvgl_unlock();
    setPackStatus(ctx, tr("Downloading..."), true);
    const error_t error = i18n::installLanguagePack(locale, ctx->eventGroup, 0, [ctx](size_t done, size_t total) {
        const auto percent = static_cast<int32_t>(total > 0 ? static_cast<uint64_t>(done) * 100 / total : 0);
        lvgl_lock();
        ctx->packProgress = percent;
        lvgl_unlock();
        if (beginUpdate(ctx)) {
            lv_bar_set_value(ctx->progressBar, percent, LV_ANIM_OFF);
            window_manager_end(ctx->window);
        }
    });
    // Making the fonts has no progress
    lvgl_lock();
    ctx->packProgress = -1;
    lvgl_unlock();
    if (error != ERROR_NONE) {
        setPackStatus(ctx, error == ERROR_NOT_SUPPORTED ? tr("The downloaded language pack is damaged.") : tr("The language pack could not be downloaded."), false);
        return false;
    }
    return true;
}

/** Downloads the pack of the pending language and sets the language. Runs on the app task. */
void installPendingPack(Context* ctx) {
    lvgl_lock();
    const int32_t pending = ctx->pendingPackLanguage;
    lvgl_unlock();
    if (pending < 0) {
        setPackStatus(ctx, "", false);
        return;
    }
    const auto language = static_cast<settings::Language>(pending);
    const char* locale = i18n::getLanguagePackLocale(language);
    i18n::LanguagePackInfo info;
    if (locale == nullptr || !i18n::getLanguagePackInfo(locale, info)) {
        setPackStatus(ctx, "", false);
        return;
    }
    // A retry after the language couldn't be set uses the pack that was installed
    if (!i18n::isLanguagePackInstalled(locale) && !downloadPack(ctx, locale, info)) {
        return;
    }
    setPackStatus(ctx, tr("Preparing fonts..."), true);
    // The Setup shows the locale already, so setting it doesn't read the catalogs of the pack that was just installed
    i18n::refreshAppDomains();
    if (!applyLanguage(ctx, language)) {
        // The step stays, so it can be retried or skipped, which keeps the saved language
        LOG_E(TAG, "Failed to set the language after installing its pack");
        setPackStatus(ctx, tr("The fonts of the language could not be prepared."), false);
        return;
    }
    // The step is removed with the pending language, so the step after it becomes the current one
    lvgl_lock();
    ctx->pendingPackLanguage = -1;
    ctx->packStatus.clear();
    lvgl_unlock();
    ctx->rebuildSteps();
    advanceTo(ctx, ctx->stepIndex);
}

#endif

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx {};
    ctx.appInstanceId = appInstanceId;
    // Reads a file
    ctx.isUpdate = loadPendingSteps(ctx.pendingSteps);
    ctx.phase = isStepShown(&ctx, "language") ? Phase::Language : Phase::Welcome;
    // Whether the location step enabled location services, which is not the case when it was skipped.
    // Without the location step it's the saved setting. Reads a file.
    bool locationEnabled = !isStepShown(&ctx, "location") && location_is_enabled();
    // The choice of the location step that was saved before the Setup ran, e.g. before an update, or -1. Reads a file.
    int32_t savedLocationChoice = -1;
    if (location_is_configured()) {
        if (!location_is_enabled()) {
            savedLocationChoice = 2;
        } else {
            savedLocationChoice = location_get_precision() == LOCATION_PRECISION_APPROXIMATE ? 1 : 0;
        }
    }
    ctx.timeZoneView = ::std::make_unique<timezone::TimeZoneView>([&ctx](const ::std::string& name, const ::std::string&) {
        ctx.timeZoneName = name;
        if (ctx.continueButton != nullptr) {
            lv_obj_remove_state(ctx.continueButton, LV_STATE_DISABLED);
        }
    });
    // A time zone that was saved before the Setup ran, e.g. before an update, is picked and shown. Reads files.
    if (settings::hasTimeZone()) {
        ctx.timeZoneName = settings::getTimeZoneName();
        if (!ctx.timeZoneName.empty()) {
            ctx.timeZoneView->preselect(ctx.timeZoneName);
        }
    }

    // The texts of the steps are in the language that is set, so they are made again when it changes
    const auto activeLanguage = settings::getLanguage();
    ctx.activeLanguage = static_cast<int32_t>(activeLanguage);
    ::std::vector<int32_t> languages;
    for (int32_t i = 0; i < static_cast<int32_t>(settings::Language::count); i++) {
        if (settings::isLanguageAvailable(static_cast<settings::Language>(i), false)) {
            languages.push_back(i);
        }
    }
    ::std::ranges::sort(languages, [](int32_t a, int32_t b) {
        return settings::isListedBefore(static_cast<settings::Language>(a), static_cast<settings::Language>(b));
    });
    // A saved language whose pack isn't installed, e.g. after an update from a firmware that had the language built in, is
    // picked and shown with the texts of the firmware, and its pack is downloaded after the Wi-Fi step
    int32_t pickedLanguage = static_cast<int32_t>(activeLanguage);
#ifdef TT_LANGUAGE_PACKS
    settings::SystemSettings savedSettings;
    if (settings::loadSystemSettings(savedSettings) && savedSettings.language != activeLanguage) {
        const char* locale = i18n::getLanguagePackLocale(savedSettings.language);
        if (locale != nullptr && settings::isLanguageAvailable(savedSettings.language, false) && !i18n::isLanguagePackUsable(locale)) {
            pickedLanguage = static_cast<int32_t>(savedSettings.language);
        }
    }
#endif
    lvgl_lock();
    for (const auto language : languages) {
        ctx.languageOrder.push_back(language);
        ctx.languageStep.choices.emplace_back(lvgl::getLanguageName(static_cast<settings::Language>(language)));
        if (language == pickedLanguage) {
            ctx.languageStep.choice = static_cast<int32_t>(ctx.languageOrder.size()) - 1;
        }
    }
    lvgl_unlock();
    ctx.rebuildSteps = [&ctx, &locationEnabled, savedLocationChoice] {
        tt::std::vector<StepConfiguration> steps;
        if (isStepShown(&ctx, "wifi")) {
            steps.push_back({
                .id = "wifi",
                .title = tr("Wi-Fi Setup"),
                .description = tr("Let's connect to a Wi-Fi access point."),
                .run = [&ctx] { enterWifiSetup(&ctx); },
                .showLast = [&ctx] { enterWifiSetup(&ctx); }
            });
        }

#ifdef TT_LANGUAGE_PACKS
        // A picked language whose pack must be downloaded, which needs the Wi-Fi of the step before
        lvgl_lock();
        const int32_t pendingPackLanguage = ctx.pendingPackLanguage;
        const tt::std::string packStatus = ctx.packStatus;
        const bool packBusy = ctx.busy;
        lvgl_unlock();
        i18n::LanguagePackInfo packInfo;
        if (pendingPackLanguage >= 0 && i18n::getLanguagePackInfo(i18n::getLanguagePackLocale(static_cast<settings::Language>(pendingPackLanguage)), packInfo)) {
            // The size of the pack is in its description on the CDN, which is only downloaded when the step runs
            const auto question = i18n::format(tr("{} needs a language pack. Download it?"), {
                settings::getDisplayName(static_cast<settings::Language>(pendingPackLanguage))
            });
            steps.push_back({
                .id = "languagepack",
                .title = tr("Language pack"),
                .description = packStatus.empty() ? tt::std::string(question.c_str()) : packStatus,
                // A status that isn't shown while busy is an error
                .continueLabel = packStatus.empty() || packBusy ? tt::std::string() : tt::std::string(tr("Retry")),
                .run = [&ctx] {
                    // Runs on the LVGL thread. The step is busy before the install is queued, so it can't be left meanwhile.
                    ctx.busy = true;
                    renderCurrent(&ctx);
                    // Downloads and makes fonts, which block
                    runOnAppTask(&ctx, [&ctx] { installPendingPack(&ctx); });
                }
            });
        }
#endif

        if (isStepShown(&ctx, "location")) {
            steps.push_back({
                .id = "location",
                .title = tr("Location Services"),
                .description = tr("Allow apps to retrieve your location. It uses GPS and/or contacts geoiplookup.io"),
                .run = [&ctx, &locationEnabled] {
                    // The order of the choices: precise, approximate, disabled
                    const int32_t choice = ctx.steps[ctx.stepIndex].choice;
                    locationEnabled = choice == 0 || choice == 1;
                    runOnAppTask(&ctx, [choice, enabled = locationEnabled] {
                        if (enabled) {
                            location_set_precision(choice == 0 ? LOCATION_PRECISION_PRECISE : LOCATION_PRECISION_APPROXIMATE);
                        }
                        location_set_enabled(enabled);
                    });
                    advanceTo(&ctx, ctx.stepIndex + 1);
                },
                .content = StepConfiguration::Content::Choice,
                .choiceTitle = tr("App location access:"),
                .choices = { tr("Precise"), tr("Approximate"), tr("Disabled") },
                .choice = savedLocationChoice
            });
        }

        // Setting the time zone also sets the radio region, as both depend on where the device is
        if (isStepShown(&ctx, "timezone")) {
            steps.push_back({
                .id = "timezone",
                .title = tr("Time Zone"),
                .description = "",
                .run = [&ctx] {
                    runOnAppTask(&ctx, [name = ctx.timeZoneName] { settings::setTimeZone(name); });
                    advanceTo(&ctx, ctx.stepIndex + 1);
                },
                .content = StepConfiguration::Content::TimeZones
            });
        }

        if (isStepShown(&ctx, "satellitetime")) {
            steps.push_back({
                .id = "satellitetime",
                .title = tr("Time from satellite"),
                .description = tr("Set time from satellite at boot?"),
                .run = [&ctx] {
                    // The order of the choices: enabled, disabled
                    const bool enabled = ctx.steps[ctx.stepIndex].choice == 0;
                    runOnAppTask(&ctx, [enabled] { settings::setGpsTimeSyncAtBoot(enabled); });
                    advanceTo(&ctx, ctx.stepIndex + 1);
                },
                .content = StepConfiguration::Content::Choice,
                .choices = { tr("Enabled"), tr("Disabled") },
                // Enabled unless location services are, as the time needs them
                .defaultChoice = [&locationEnabled] {
                    return locationEnabled ? 0 : 1;
                }
            });
        }

        if (isStepShown(&ctx, "mesh")) {
            // The first choice is "Disabled", followed by the backends
            auto backendIds = ::std::make_shared<tt::std::vector<tt::std::string>>();
            tt::std::vector<tt::std::string> labels = { tr("Disabled") };
            for (size_t i = 0; i < mesh_get_backend_count(); i++) {
                char id[MESH_BACKEND_ID_MAX_LENGTH + 1];
                if (mesh_get_backend_id(i, id, sizeof(id)) == ERROR_NONE) {
                    backendIds->emplace_back(id);
                    labels.push_back(getMeshBackendLabel(id));
                }
            }
            // Keeps the current setting, so accepting the default doesn't disable Mesh for a user who enabled it
            int32_t currentChoice = 0;
            char currentBackend[MESH_BACKEND_ID_MAX_LENGTH + 1];
            if (mesh_is_enabled() && mesh_get_backend(currentBackend, sizeof(currentBackend)) == ERROR_NONE) {
                for (size_t i = 0; i < backendIds->size(); i++) {
                    if ((*backendIds)[i] == currentBackend) {
                        currentChoice = static_cast<int32_t>(i) + 1;
                        break;
                    }
                }
            }
            steps.push_back({
                .id = "mesh",
                .title = "Mesh",
                .description = tr("Enable Mesh?"),
                .run = [&ctx, backendIds] {
                    const int32_t choice = ctx.steps[ctx.stepIndex].choice;
                    runOnAppTask(&ctx, [backendIds, choice] {
                        if (choice > 0 && choice <= static_cast<int32_t>(backendIds->size())) {
                            mesh_set_backend((*backendIds)[choice - 1].c_str());
                            mesh_set_enabled(true);
                        } else {
                            mesh_set_enabled(false);
                        }
                    });
                    advanceTo(&ctx, ctx.stepIndex + 1);
                },
                .content = StepConfiguration::Content::Choice,
                .choices = ::std::move(labels),
                .choice = currentChoice
            });
        }
        lvgl_lock();
        // A choice that was picked is kept with its step, also when the language pack step was added or removed
        for (auto& step : steps) {
            for (const auto& previous : ctx.steps) {
                if (strcmp(previous.id, step.id) == 0 && previous.choice >= 0) {
                    step.choice = previous.choice;
                }
            }
        }
        ctx.steps = ::std::move(steps);
        lvgl_unlock();
    };
    ctx.rebuildSteps();
#ifdef TT_LANGUAGE_PACKS
    if (pickedLanguage != static_cast<int32_t>(activeLanguage)) {
        LOG_I(TAG, "The pack of the saved language %s isn't installed", settings::toString(static_cast<settings::Language>(pickedLanguage)).c_str());
        showSetupInLanguage(&ctx, static_cast<settings::Language>(pickedLanguage));
    }
#endif
    ctx.onLanguagePicked = [&ctx](int32_t choice) {
        // Runs on the LVGL thread, which holds the lock
        const uint32_t request = ++ctx.languageRequest;
        // Saving the language reads and writes files, and the texts of the steps are made again in it
        runOnAppTask(&ctx, [&ctx, choice, request] {
            if (choice < 0 || choice >= static_cast<int32_t>(ctx.languageOrder.size())) {
                return;
            }
            const auto language = static_cast<settings::Language>(ctx.languageOrder[choice]);
            lvgl_lock();
            const bool latest = request == ctx.languageRequest;
            ctx.pendingPackLanguage = -1;
            ctx.packStatus.clear();
            lvgl_unlock();
            if (!latest) {
                return;
            }
#ifdef TT_LANGUAGE_PACKS
            const char* locale = i18n::getLanguagePackLocale(language);
            if (locale != nullptr && !i18n::isLanguagePackInstalled(locale)) {
                // A pack on a storage card is installed right away, otherwise it's downloaded after the Wi-Fi step
                const bool installed = i18n::isLanguagePackOnStorage(locale) && i18n::installLanguagePack(locale, ctx.eventGroup, 0) == ERROR_NONE;
                if (!installed) {
                    showSetupInLanguage(&ctx, language);
                    return;
                }
                // The locale can be shown already, from an earlier pick
                i18n::refreshAppDomains();
            }
#endif
            applyLanguage(&ctx, language, request);
            renderAgain(&ctx);
        });
    };

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    ctx.eventGroup = &event_group;
    if (task_event_group_claim_bit(&event_group, &ctx.taskActionBit) != ERROR_NONE) {
        LOG_W(TAG, "Failed to claim a task action bit");
    }
    wifiStart(&ctx, &event_group);

    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &ctx.window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        task_event_group_wait_any(&event_group, nullptr, portMAX_DELAY);
        buildWindow(&ctx);

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            switch (event.type) {
                case APP_EVENT_CLOSE:
                    shouldClose = true;
                    break;
                case APP_EVENT_RESULT:
                    if (event.result.launch_id == ctx.pendingStepDialogId) {
                        ctx.pendingStepDialogId = 0;
                        const auto& onResult = ctx.steps[ctx.stepIndex].onResult;
                        if (onResult != nullptr) {
                            onResult(event.result.result);
                        }
                        advanceTo(&ctx, ctx.stepIndex + 1);
                    }
                    app_manager_stop(event.result.launch_id);
                    break;
                default:
                    break;
            }
            if (shouldClose) break;
        }

        wifiProcess(&ctx);
        processTaskActions(&ctx);
    }

    wifiStop(&ctx);

    window_manager_close(ctx.window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

bool isStepAvailable(const char* id) {
    const ::std::string_view name = id;
    if (name == "language") return LANGUAGE_SELECTION;
    if (name == "satellitetime") return device_exists_of_type(&GPS_TYPE);
    if (name == "mesh") return isMeshSupported();
    return true;
}

bool isStepShown(const Context* ctx, const char* id) {
    return ::std::ranges::any_of(ctx->pendingSteps, [id](const char* pending) { return strcmp(pending, id) == 0; });
}

void start() {
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.setup",
    .name = "Setup",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

}

